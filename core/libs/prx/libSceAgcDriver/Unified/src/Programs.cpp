#include "prx/libSceAgcDriver/Unified/include/Programs.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/InterfaceHistory.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/RelocationRuns.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/HostStall.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Draw.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderInputState.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Shaders.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include "Optimization/ShaderStageInputInfo.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "ControlFlow/RequestSerializer.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <set>
#include <stdexcept>
#include <spirv/unified1/spirv.hpp>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AgcDriver::Unified::Resolve {

namespace {

using Stage = ShaderRecompiler::ShaderStage;
using Role = ShaderRecompiler::ProgramRole;

void traceDescriptorBases(std::uint64_t address, std::size_t bytes) {
    struct Filter {
        std::uint64_t low = 0;
        std::uint64_t high = 0;
        std::uint32_t format = 7;
        std::uint32_t tile = 4;
        double afterSeconds = 0.0;
    };
    static const auto start = std::chrono::steady_clock::now();
    static const Filter filter = [] {
        Filter parsed;
        const char* value = std::getenv("APS5_RECODE_TRACE_TSHARP_SHAPE");
        if (value == nullptr) return parsed;
        char* end = nullptr;
        parsed.low = std::strtoull(value, &end, 16);
        if (end != nullptr && *end == '-') parsed.high = std::strtoull(end + 1, &end, 16);
        if (end != nullptr && *end == ':') parsed.format = static_cast<std::uint32_t>(std::strtoul(end + 1, &end, 10));
        if (end != nullptr && *end == ':') parsed.tile = static_cast<std::uint32_t>(std::strtoul(end + 1, &end, 10));
        if (end != nullptr && *end == ':') parsed.afterSeconds = std::strtod(end + 1, &end);
        return parsed;
    }();
    const std::pair<std::uint64_t, std::uint64_t> window{filter.low, filter.high};
    if (window.second <= window.first || address >= window.second || address + bytes <= window.first) return;
    if (filter.afterSeconds > 0.0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() < filter.afterSeconds) return;
    const auto begin = std::max(address, window.first);
    const auto end = std::min<std::uint64_t>(address + bytes, window.second);
    if (end - begin > (std::uint64_t{64} << 20u)) return;
    std::vector<std::byte> data(static_cast<std::size_t>(end - begin));
    try {
        GuestMemory::ReadCommitted(begin, data);
    } catch (const std::exception&) {
        return;
    }
    static std::mutex mutex;
    static std::unordered_map<std::uint64_t, std::uint64_t> last;
    static std::uint64_t printed = 0;
    const auto first = static_cast<std::size_t>((32u - (begin & 31u)) & 31u);
    for (std::size_t offset = first; offset + 32u <= data.size(); offset += 32u) {
        std::array<std::uint32_t, 8> words{};
        std::memcpy(words.data(), data.data() + offset, sizeof(words));
        if (((words[1] >> 30u) | ((words[2] & 0xfffu) << 2u)) != 1023u || ((words[2] >> 14u) & 0x3fffu) != 1023u) continue;
        const auto decoded = Graphics::TryDecodeTextureResource(words);
        if (decoded.rejection != nullptr || decoded.resource.format != filter.format || static_cast<std::uint32_t>(decoded.resource.tileMode) != filter.tile) continue;
        const auto slot = begin + offset;
        std::lock_guard lock(mutex);
        if (printed >= 40000u || (last.size() >= 64u && !last.contains(slot))) continue;
        if (const auto found = last.find(slot); found != last.end() && found->second == decoded.resource.baseAddress) continue;
        last[slot] = decoded.resource.baseAddress;
        ++printed;
        const auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        std::fprintf(stderr, "[recode-tsharp-shape] at %lld us slot 0x%llx base 0x%llx gpu-written %d pending %d\n", static_cast<long long>(microseconds), static_cast<unsigned long long>(slot), static_cast<unsigned long long>(decoded.resource.baseAddress), MemoryCore::Get().Written().Any(slot, 32u) ? 1 : 0, MemoryCore::Get().GpuWritesPending(slot, 32u) ? 1 : 0);
    }
}

ShaderMemory::PendingWrite capturePendingSpan(std::uint64_t address, std::size_t bytes, std::span<std::byte> known) {
    static const bool traces = std::getenv("APS5_RECODE_TRACE_CAPTURE_PENDING") != nullptr;
    static const bool settles = std::getenv("APS5_RECODE_SETTLE_CAPTURE") != nullptr;
    if (!traces && !settles && Record::RecordActive()) {
        traceDescriptorBases(address, bytes);
        return ShaderMemory::PendingWrite::None;
    }
    if (settles) NoteCaptureHazard(address, bytes);
    if ((traces || settles) && MemoryCore::Get().Written().Any(address, bytes)) {
        static std::atomic<std::uint64_t> overlaps{0};
        static std::atomic<std::uint64_t> settled{0};
        static std::atomic<std::uint64_t> unsettled{0};
        overlaps.fetch_add(1, std::memory_order_relaxed);
        if (settles) (MemoryCore::Get().SettleGpuWrites(address, bytes) ? settled : unsettled).fetch_add(1, std::memory_order_relaxed);
        if (traces) {
            static std::mutex mutex;
            static std::vector<std::uint64_t> pages;
            std::lock_guard lock(mutex);
            const auto page = address & ~std::uint64_t{0xfff};
            if (pages.size() < 400u && std::ranges::find(pages, page) == pages.end()) {
                pages.push_back(page);
                const auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                const auto [waitsFailed, stillPending] = MemoryCore::Get().SettleFailures();
                const auto [writerWaits, writerTimeouts] = ResolvedWriterWaits();
                std::fprintf(stderr, "[recode-capture-pending] at %lld us 0x%llx+0x%llx GPU-written not landed, overlaps %llu, settled %llu, unsettled %llu (waits failed %llu, still pending %llu), waits for resolved writers %llu (timed out %llu)\n", static_cast<long long>(microseconds), static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(overlaps.load()), static_cast<unsigned long long>(settled.load()), static_cast<unsigned long long>(unsettled.load()), static_cast<unsigned long long>(waitsFailed), static_cast<unsigned long long>(stillPending), static_cast<unsigned long long>(writerWaits), static_cast<unsigned long long>(writerTimeouts));
            }
        }
    }
    traceDescriptorBases(address, bytes);
    return DriverDetail::Driver::QueryPendingSpan(address, bytes, known);
}

constexpr std::array<const char*, 18> MissPartNames{"buffers", "image addresses in descriptors", "samplers", "image records", "image addresses", "image descriptors", "table bases", "table words", "table pointers and codes", "uniform fill", "srt and user-data sizes", "other image descriptor words", "table counts and flags", "table read ranges", "table ranges", "registered image extents and access", "partial threads", "push offset and pixel state"};

std::array<std::uint64_t, MissPartNames.size()> missParts(const ShaderRecompiler::ResourceSnapshot& snapshot) {
    std::array<std::uint64_t, MissPartNames.size()> parts{};
    const auto mix = [](std::uint64_t& hash, std::uint64_t value) {
        hash ^= value;
        hash *= 0x100000001b3ull;
    };
    const auto descriptors = [&](std::uint64_t& hash, const std::vector<ShaderRecompiler::DescriptorValue>& values) {
        mix(hash, values.size());
        for (const auto& value : values) {
            for (std::uint32_t index = 0; index < value.dwordCount && index < value.dwords.size(); ++index) mix(hash, value.dwords[index]);
        }
    };
    descriptors(parts[0], snapshot.buffers);
    mix(parts[11], snapshot.images.size());
    for (const auto& value : snapshot.images) {
        if (value.dwordCount == 0u) continue;
        mix(parts[1], value.dwords[0]);
        mix(parts[1], value.dwords[1] & 0xffu);
        if (value.dwordCount > 1u) mix(parts[11], value.dwords[1] & ~0xffu);
        for (std::uint32_t index = 2; index < value.dwordCount && index < value.dwords.size(); ++index) mix(parts[11], value.dwords[index]);
    }
    descriptors(parts[2], snapshot.samplers);
    for (const auto& view : snapshot.registeredImages) {
        mix(parts[3], view.record);
        mix(parts[3], view.backingSerial);
        mix(parts[4], view.address);
        mix(parts[4], view.rangeAddress);
        mix(parts[4], view.allocationAddress);
        for (const auto word : view.provenance.dwords) mix(parts[5], word);
        for (const auto word : view.effective.dwords) mix(parts[5], word);
        mix(parts[15], view.resource);
        mix(parts[15], view.rangeBytes);
        mix(parts[15], view.allocationBytes);
        mix(parts[15], (view.hasRange ? 1u : 0u) | (view.readable ? 2u : 0u) | (view.writable ? 4u : 0u) | (view.gpu ? 8u : 0u));
    }
    const auto table = [&](const ShaderRecompiler::ImageTableColumnSnapshot& column) {
        mix(parts[6], column.base);
        mix(parts[6], column.size);
        mix(parts[7], column.words.Hash());
        mix(parts[8], column.pointers.Hash());
        mix(parts[8], column.codes.Hash());
        mix(parts[12], column.records);
        mix(parts[12], column.keys);
        mix(parts[12], column.fault);
        mix(parts[12], (column.outside ? 1u : 0u) | (column.nested ? 2u : 0u) | (column.pointerKeyed ? 4u : 0u));
        mix(parts[13], column.readRanges.Hash());
    };
    mix(parts[12], snapshot.tables.shader);
    for (const auto& column : snapshot.tables.tables) table(column);
    for (const auto& column : snapshot.tables.nested) table(column);
    for (const auto& [base, size] : snapshot.tables.ranges) {
        mix(parts[14], base);
        mix(parts[14], size);
    }
    mix(parts[9], static_cast<std::uint64_t>(snapshot.uniformFill.kind));
    mix(parts[9], snapshot.uniformFill.value);
    mix(parts[10], snapshot.flattenedSrt.size());
    mix(parts[10], snapshot.userData.size());
    return parts;
}

struct TemplateMisses {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::array<std::uint64_t, MissPartNames.size()>> last;
    std::array<std::uint64_t, MissPartNames.size()> changed{};
    std::uint64_t compared = 0;
    std::uint64_t nothingChanged = 0;
    std::chrono::steady_clock::time_point reported = std::chrono::steady_clock::now();
};

void noteTemplateMiss(std::uint64_t codeAddress, const ShaderRecompiler::ResourceSnapshot& snapshot, const ShaderRecompiler::RecompileRequest& request) {
    static const bool noted = std::getenv("APS5_RECODE_TEMPLATE_MISS_FIELDS") != nullptr;
    if (!noted) return;
    static auto& misses = *new TemplateMisses();
    auto parts = missParts(snapshot);
    const auto mix = [](std::uint64_t& hash, std::uint64_t value) {
        hash ^= value;
        hash *= 0x100000001b3ull;
    };
    if (request.context.compute) {
        for (const auto threads : request.context.compute->partialThreads) mix(parts[16], threads);
    }
    mix(parts[17], request.layout.pushConstantOffsetBytes);
    if (request.context.pixel) {
        for (const auto mapping : request.context.pixel->targetExportMapping) mix(parts[17], mapping);
        for (const auto packing : request.context.pixel->targetExportPacking) mix(parts[17], static_cast<std::uint64_t>(packing));
        mix(parts[17], request.context.pixel->dualSourceBlend);
        mix(parts[17], request.context.pixel->reversedBlend);
        mix(parts[17], static_cast<std::uint64_t>(request.context.pixel->rasterPrimitive));
        mix(parts[17], request.context.pixel->layerExported);
        mix(parts[17], request.context.pixel->targetMerges.size());
    }
    std::lock_guard lock(misses.mutex);
    const auto [found, inserted] = misses.last.try_emplace(codeAddress, parts);
    if (!inserted) {
        misses.compared++;
        bool any = false;
        for (std::size_t index = 0; index < parts.size(); ++index) {
            if (parts[index] == found->second[index]) continue;
            misses.changed[index]++;
            any = true;
        }
        if (!any) misses.nothingChanged++;
        found->second = parts;
    }
    if (const auto now = std::chrono::steady_clock::now(); now - misses.reported >= std::chrono::seconds(10)) {
        misses.reported = now;
        std::string line = "[recode-template-misses] (cumulative) builds compared with the program's previous build " + std::to_string(misses.compared) + ", none of these parts changed " + std::to_string(misses.nothingChanged) + "; changed:";
        for (std::size_t index = 0; index < parts.size(); ++index) line += std::string(" ") + MissPartNames[index] + " " + std::to_string(misses.changed[index]) + ";";
        std::fprintf(stderr, "%s\n", line.c_str());
    }
}

void captureBorderColors(const QueueState& queue, ProgramSet& out) {
    out.borderColors.clear();
    for (const auto& stage : out.stages) {
        if (!stage.result->directHeap || stage.capture->snapshot.samplers.empty()) continue;
        const auto& samplers = stage.capture->snapshot.samplers;
        for (const auto& binding : stage.variant->info.bindings.descriptors) {
            if (binding.kind != ShaderRecompiler::DescriptorBindingKind::Samplers) continue;
            for (const auto resource : binding.resources) {
                if (resource >= samplers.size()) continue;
                const auto index = Graphics::BorderColorTableIndex(std::span(samplers[resource].dwords).first(4));
                if (!index || std::ranges::any_of(out.borderColors, [&](const auto& entry) { return entry.first == *index; })) continue;
                const auto base = stage.stage == Stage::Compute
                    ? Graphics::BorderColorTableBase(queue.userConfig, Graphics::ComputeBorderColorBase)
                    : Graphics::BorderColorTableBase(queue.context, Graphics::GraphicsBorderColorBase);
                if (!base) throw std::runtime_error("sampler reads border color table entry " + std::to_string(*index) + ", but the table base register was never written");
                const auto address = Graphics::BorderColorTableEntry(*base, *index);
                Graphics::BorderColor color{};
                const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::Capture);
                GuestMemory::Read(address, std::as_writable_bytes(std::span(color)), 4);
                out.decodeReads.emplace_back(address, sizeof(color));
                out.borderColors.emplace_back(*index, color);
            }
        }
    }
}

constexpr std::size_t CaptureReadLimitBytes = 64u << 10u;

void appendMaterializedReads(std::span<const ShaderRecompiler::MemoryRegion> memory, std::size_t from, std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads) {
    for (std::size_t index = from; index < memory.size(); ++index) {
        const auto& region = memory[index];
        if (region.guestAddress == 0u || region.bytes.empty() || region.bytes.size() > CaptureReadLimitBytes) continue;
        reads.emplace_back(region.guestAddress, static_cast<std::uint64_t>(region.bytes.size()));
    }
}

bool readOnlyDepthBoundsCompare() {
    static const bool enabled = [] {
        const auto* value = std::getenv("APS5_READONLY_DEPTH_BOUNDS_COMPARE");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return enabled;
}

bool tablesRouted() {
    static const bool enabled = [] {
        const auto* value = RouteValue("APS5_RECODE_TABLES");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return enabled;
}

template <typename T>
std::uint64_t capacityBytes(const std::vector<T>& values) {
    return static_cast<std::uint64_t>(values.capacity()) * sizeof(T);
}

void reportLargeTemplate(const ShaderRecompiler::ResultTemplate& shape) {
    static std::atomic<bool> reported{false};
    const auto bytes = ShaderRecompiler::ResultTemplateBytes(shape);
    if (bytes < (256u << 10u) || reported.exchange(true)) return;
    const auto& result = *shape.result;
    std::uint64_t descriptors = 0;
    std::uint64_t largestBinding = 0;
    for (const auto& binding : result.bindings) {
        descriptors += capacityBytes(binding.guestDescriptor);
        largestBinding = std::max<std::uint64_t>(largestBinding, binding.guestDescriptor.size());
    }
    std::uint64_t readRanges = capacityBytes(result.imageTableReadRanges);
    for (const auto& ranges : result.imageTableReadRanges) readRanges += capacityBytes(ranges);
    std::fprintf(stderr, "[recode-resolve] first large template: %llu bytes; %zu bindings, descriptor words %llu bytes (largest %llu words), push %zu, table poison %llu, table ranges %llu, table read ranges %llu, vertex patches %llu, runtime images %llu, fragment parameters %llu, vertex attributes %llu\n", static_cast<unsigned long long>(bytes), result.bindings.size(), static_cast<unsigned long long>(descriptors), static_cast<unsigned long long>(largestBinding), result.pushConstants.size(), static_cast<unsigned long long>(capacityBytes(result.imageTablePoison)), static_cast<unsigned long long>(capacityBytes(result.imageTableRanges)), static_cast<unsigned long long>(readRanges), static_cast<unsigned long long>(capacityBytes(result.vertexInputPatches)), static_cast<unsigned long long>(capacityBytes(result.runtimeImageResources)), static_cast<unsigned long long>(capacityBytes(result.fragmentParameters)), static_cast<unsigned long long>(capacityBytes(result.vertexAttributes)));
}

struct ForkSeen {
    std::vector<std::uint64_t> modules;
    ShaderRecompiler::ResourceSnapshot last;
};

void appendDescriptorChanges(std::string& line, const char* kind, const std::vector<ShaderRecompiler::DescriptorValue>& before, const std::vector<ShaderRecompiler::DescriptorValue>& after, std::uint32_t& shown) {
    if (before.size() != after.size()) {
        line += " " + std::string(kind) + "s " + std::to_string(before.size()) + "->" + std::to_string(after.size());
        return;
    }
    for (std::size_t index = 0; index < after.size(); ++index) {
        const auto& a = before[index];
        const auto& b = after[index];
        for (std::uint32_t word = 0; word < std::max(a.dwordCount, b.dwordCount) && word < b.dwords.size(); ++word) {
            if (a.dwords[word] == b.dwords[word]) continue;
            if (shown++ >= 8u) return;
            char text[96];
            std::snprintf(text, sizeof(text), " %s%zu.w%u %08x->%08x", kind, index, word, a.dwords[word], b.dwords[word]);
            line += text;
        }
    }
}

void reportModuleFork(std::uint64_t codeAddress, const ShaderRecompiler::ResultTemplate& shape, const ShaderRecompiler::ResourceSnapshot& snapshot) {
    if (!Downgrades::Active() || shape.result == nullptr) return;
    static std::mutex mutex;
    static std::unordered_map<std::uint64_t, ForkSeen> seen;
    static std::uint32_t lines = 0;
    const auto module = shape.result->spirv.ContentHash().low;
    std::lock_guard lock(mutex);
    auto& entry = seen[codeAddress];
    const bool known = std::ranges::find(entry.modules, module) != entry.modules.end();
    if (!known && !entry.modules.empty() && lines < 400u) {
        ++lines;
        std::string line;
        std::uint32_t shown = 0;
        appendDescriptorChanges(line, "image", entry.last.images, snapshot.images, shown);
        appendDescriptorChanges(line, "sampler", entry.last.samplers, snapshot.samplers, shown);
        appendDescriptorChanges(line, "buffer", entry.last.buffers, snapshot.buffers, shown);
        if (entry.last.registeredImages.size() != snapshot.registeredImages.size()) line += " registered " + std::to_string(entry.last.registeredImages.size()) + "->" + std::to_string(snapshot.registeredImages.size());
        if (entry.last.userData != snapshot.userData) line += " userData";
        if (entry.last.flattenedSrt != snapshot.flattenedSrt) line += " flattenedSrt";
        std::fprintf(stderr, "[recode-module-fork] %016llx module %zu %016llx:%s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), entry.modules.size() + 1u, static_cast<unsigned long long>(module), line.empty() ? " no descriptor word differs" : line.c_str());
    }
    if (!known) entry.modules.push_back(module);
    entry.last = snapshot;
}

void scalarCensus(std::uint64_t codeAddress, std::span<const std::uint32_t> code) {
    static const bool counts = std::getenv("APS5_RECODE_SCALAR_CENSUS") != nullptr;
    if (!counts) return;
    static std::mutex mutex;
    static std::unordered_map<std::uint64_t, std::uint64_t> seen;
    static auto reported = std::chrono::steady_clock::now();
    {
        std::lock_guard lock(mutex);
        const bool fresh = seen[codeAddress]++ == 0u;
        if (std::chrono::steady_clock::now() - reported > std::chrono::seconds(20)) {
            reported = std::chrono::steady_clock::now();
            std::vector<std::pair<std::uint64_t, std::uint64_t>> top;
            for (const auto& [address, uses] : seen) top.emplace_back(uses, address);
            std::sort(top.rbegin(), top.rend());
            std::string line;
            for (std::size_t index = 0; index < top.size() && index < 16u; ++index) {
                char text[48];
                std::snprintf(text, sizeof(text), " %016llx:%llu", static_cast<unsigned long long>(Downgrades::ProgramHash(top[index].second)), static_cast<unsigned long long>(top[index].first));
                line += text;
            }
            std::fprintf(stderr, "[recode-scalar-uses] most resolved programs:%s\n", line.c_str());
        }
        if (!fresh) return;
    }
    try {
        std::uint32_t bufferLoads = 0;
        std::uint32_t bufferDwords = 0;
        std::uint32_t addressLoads = 0;
        std::uint32_t addressDwords = 0;
        std::uint32_t vectorLoads = 0;
        std::size_t instructions = 0;
        for (std::uint32_t word = 0; word < code.size();) {
            const auto instruction = ShaderRecompiler::DecodeRdnaInstruction(word * 4u, code, word);
            word += std::max(instruction.wordCount, 1u);
            instructions++;
            if (instruction.op == ShaderRecompiler::RdnaOpcode::SEndpgm) break;
            if (instruction.family == ShaderRecompiler::RdnaInstructionFamily::MUBUF || instruction.family == ShaderRecompiler::RdnaInstructionFamily::MTBUF || instruction.family == ShaderRecompiler::RdnaInstructionFamily::FLAT) vectorLoads++;
            if (instruction.family != ShaderRecompiler::RdnaInstructionFamily::SMEM) continue;
            const auto op = instruction.op;
            const bool buffer = op >= ShaderRecompiler::RdnaOpcode::SBufferLoadDword && op <= ShaderRecompiler::RdnaOpcode::SBufferLoadDwordx16;
            const bool address = op >= ShaderRecompiler::RdnaOpcode::SLoadDword && op <= ShaderRecompiler::RdnaOpcode::SLoadDwordx16;
            if (buffer) {
                bufferLoads++;
                bufferDwords += instruction.dataDwordCount;
            } else if (address) {
                addressLoads++;
                addressDwords += instruction.dataDwordCount;
            }
        }
        std::fprintf(stderr, "[recode-scalar-loads] %016llx: %zu instructions, s_buffer_load %u (%u dwords), s_load %u (%u dwords), vector memory %u\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), instructions,bufferLoads, bufferDwords, addressLoads, addressDwords, vectorLoads);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[recode-scalar-loads] %016llx: not decoded: %s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), error.what());
    }
}

bool usesSamplerTables(const ShaderRecompiler::ShaderInfo& info) {
    return std::ranges::any_of(info.samplers, [](const auto& sampler) { return sampler.table != ShaderRecompiler::NoTable; });
}

bool usesImageTables(const ShaderRecompiler::ShaderInfo& info) {
    return std::ranges::any_of(info.images, [](const auto& image) { return image.table != ShaderRecompiler::NoTable; });
}

class ProbeScope {
public:
    explicit ProbeScope(std::uint64_t codeAddress) : active(probed(codeAddress)) {
        if (active) ShaderRecompiler::SetDebugProbeActive(true);
    }
    ~ProbeScope() {
        if (active) ShaderRecompiler::SetDebugProbeActive(false);
    }
    ProbeScope(const ProbeScope&) = delete;
    ProbeScope& operator=(const ProbeScope&) = delete;
    [[nodiscard]] bool Active() const { return active; }

private:
    static bool probed(std::uint64_t codeAddress) {
        static const char* list = std::getenv("APS5_RECODE_PROBE");
        if (list == nullptr || *list == '\0') return false;
        const auto hash = Downgrades::ProgramHash(codeAddress);
        if (!Downgrades::ListedHash(list, hash)) return false;
        static std::atomic<std::uint32_t> compiles{0};
        if (compiles.fetch_add(1) < 16u) std::fprintf(stderr, "[recode-probe] compiling program %016llx at 0x%llx with APS5_PROBE=%s\n", static_cast<unsigned long long>(hash), static_cast<unsigned long long>(codeAddress), std::getenv("APS5_PROBE") != nullptr ? std::getenv("APS5_PROBE") : "(unset)");
        return true;
    }

    bool active = false;
};

bool captureMemoEnabled() {
    static const bool enabled = std::getenv("APS5_RECODE_NO_CAPTURE_MEMO") == nullptr;
    return enabled;
}

struct CaptureMemoKey {
    const void* artifact = nullptr;
    std::uint64_t codeAddress = 0;
    std::uint32_t stage = 0;
    std::uint32_t pushOffset = 0;
    std::uint32_t pushBudget = 0;
    std::uint32_t firstUserSgpr = 0;
    std::uint32_t waveSize = 0;
    std::uint32_t userDataCount = 0;
    std::uint64_t userDataMask = 0;
    std::array<std::uint32_t, 64> userData{};
    std::uint64_t pixelHash = 0;
    std::uint64_t floatModeBits = 0;
    std::uint64_t vertexHash = 0;
    std::uint64_t computeHash = 0;

    bool operator==(const CaptureMemoKey&) const = default;
};

std::uint64_t hashCaptureMemoKey(const CaptureMemoKey& key) {
    std::uint64_t hash = 14695981039346656037ull;
    const auto mix = [&](std::uint64_t value) {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    mix(reinterpret_cast<std::uintptr_t>(key.artifact));
    mix(key.codeAddress);
    mix((static_cast<std::uint64_t>(key.stage) << 32u) | key.pushOffset);
    mix((static_cast<std::uint64_t>(key.pushBudget) << 32u) | key.firstUserSgpr);
    mix((static_cast<std::uint64_t>(key.waveSize) << 32u) | key.userDataCount);
    mix(key.userDataMask);
    for (std::uint32_t i = 0; i < key.userDataCount; ++i) mix(key.userData[i]);
    mix(key.pixelHash);
    mix(key.floatModeBits);
    mix(key.vertexHash);
    mix(key.computeHash);
    return hash;
}

struct SpanDigest {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
    bool operator==(const SpanDigest&) const = default;
};

SpanDigest digestBytes(const void* data, std::size_t size) {
    if (size <= 16u) {
        SpanDigest raw{};
        if (size != 0u) std::memcpy(&raw, data, size);
        return raw;
    }
    const auto* ptr = static_cast<const std::byte*>(data);
    std::uint64_t h0 = 0x9e3779b97f4a7c15ull ^ size;
    std::uint64_t h1 = 0xbf58476d1ce4e5b9ull ^ (size * 0x94d049bb133111ebull);
    std::uint64_t h2 = 0x94d049bb133111ebull ^ (size * 0x9e3779b97f4a7c15ull);
    std::uint64_t h3 = 0x517cc1b727220a95ull ^ (size * 0xbf58476d1ce4e5b9ull);
    std::size_t offset = 0;
    while (offset + 32u <= size) {
        std::uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        std::memcpy(&w0, ptr + offset, 8u);
        std::memcpy(&w1, ptr + offset + 8u, 8u);
        std::memcpy(&w2, ptr + offset + 16u, 8u);
        std::memcpy(&w3, ptr + offset + 24u, 8u);
        h0 = (h0 ^ w0) * 0x9e3779b185ebca87ull;
        h1 = (h1 ^ w1) * 0xc2b2ae3d27d4eb4full;
        h2 = (h2 ^ w2) * 0x165667b19e3779f9ull;
        h3 = (h3 ^ w3) * 0x85ebca77c2b2ae63ull;
        offset += 32u;
    }
    while (offset + 8u <= size) {
        std::uint64_t word = 0;
        std::memcpy(&word, ptr + offset, 8u);
        h0 = (h0 ^ word) * 0x9e3779b185ebca87ull;
        offset += 8u;
    }
    if (offset < size) {
        std::uint64_t tail = 0;
        std::memcpy(&tail, ptr + offset, size - offset);
        h1 = (h1 ^ tail) * 0xc2b2ae3d27d4eb4full;
    }
    h0 ^= h2 ^ (h0 >> 29u);
    h1 ^= h3 ^ (h1 >> 31u);
    h0 *= 0xff51afd7ed558ccdull;
    h1 *= 0xbf58476d1ce4e5b9ull;
    h0 ^= h0 >> 33u;
    h1 ^= h1 >> 27u;
    return {h0, h1};
}

struct WatchedSpan {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
    SpanDigest digest{};
    std::int8_t baseWord = -1;
    std::uint32_t baseValue = 0;
};

struct SpanMark {
    std::atomic<std::uint64_t> mark{0};
    std::atomic<std::uint64_t> link{0};

    [[nodiscard]] static std::uint64_t Of(std::uint64_t stamp, std::uint64_t address) {
        const auto mixed = (stamp ^ (address * 0x9e3779b97f4a7c15ull)) * 0xbf58476d1ce4e5b9ull;
        return mixed != 0u ? mixed : 1u;
    }

    void Set(std::uint64_t stamp, std::uint64_t address) {
        const auto made = stamp != 0u ? Of(stamp, address) : 0u;
        link.store(address ^ made, std::memory_order_relaxed);
        mark.store(made, std::memory_order_relaxed);
    }
};

struct CaptureMemoBody {
    std::uint64_t allocationsGeneration = 0;
    std::uint64_t relocatableMask = 0;
    std::uint64_t patchWords = 0;
    std::uint64_t templateKey = 0;
    std::vector<WatchedSpan> watched;
    std::unique_ptr<SpanMark[]> marks;
    mutable std::atomic<std::uint64_t> verifiedSerial{0};
    mutable std::atomic<std::uint64_t> used{0};
    mutable std::atomic<std::uint32_t> hitCount{0};
    std::shared_ptr<const ShaderRecompiler::ResourceCapture> capture;
    std::shared_ptr<const ShaderRecompiler::RecompileResult> result;
    std::shared_ptr<const ShaderRecompiler::ResultTemplate> shape;
    ShaderRecompiler::TemplateWords words;
    std::vector<std::array<std::uint32_t, 8>> targetMerges;
};

struct CaptureMemoEntry {
    CaptureMemoKey key;
    std::size_t watchedBytes = 0;
    std::shared_ptr<const CaptureMemoBody> body;

    [[nodiscard]] bool Occupied() const { return body != nullptr; }
    [[nodiscard]] std::uint32_t Hits() const { return body->hitCount.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t Used() const { return body->used.load(std::memory_order_relaxed); }
};

struct CaptureMemoTable {
    static constexpr std::size_t Sets = 8192;
    static constexpr std::size_t Ways = 4;
    static constexpr std::size_t Stripes = 64;
    static constexpr std::size_t MaskSlots = 8192;
    static constexpr std::size_t MaxTotalWatchedBytes = std::size_t{48} << 20u;
    struct ArtifactMask {
        const void* artifact = nullptr;
        std::uint64_t mask = 0;
    };
    std::array<SrwMutex, Stripes> stripes;
    std::array<SrwMutex, Stripes> maskStripes;
    std::array<std::array<CaptureMemoEntry, Ways>, Sets> sets{};
    std::array<ArtifactMask, MaskSlots> artifactMasks{};
    std::array<CaptureMemoKey, MaskSlots> lastArtifactKey{};
    std::array<std::uint64_t, MaskSlots> lastAsBase{};
    std::array<std::uint64_t, MaskSlots> lastAsValue{};
    std::atomic<std::uint64_t> clock{0};
    std::atomic<std::uint64_t> hits{0};
    std::atomic<std::uint64_t> relocatedHits{0};
    std::atomic<std::uint64_t> patchedHits{0};
    std::atomic<std::uint64_t> patchRefused{0};
    std::atomic<std::uint64_t> patchOtherShape{0};
    std::atomic<std::uint64_t> misses{0};
    std::atomic<std::uint64_t> missFirstArtifact{0};
    std::atomic<std::uint64_t> missUserData{0};
    std::atomic<std::uint64_t> missPixelHash{0};
    std::atomic<std::uint64_t> missVertexHash{0};
    std::atomic<std::uint64_t> missComputeHash{0};
    std::atomic<std::uint64_t> missOtherKey{0};
    std::atomic<std::uint64_t> udNonRefillable{0};
    std::atomic<std::uint64_t> udAsValueOnly{0};
    std::atomic<std::uint64_t> udAsBaseAndValue{0};
    std::atomic<std::uint64_t> udRelocDropped{0};
    std::atomic<std::uint64_t> udChgBaseOnly{0};
    std::atomic<std::uint64_t> udChgBaseVal{0};
    std::atomic<std::uint64_t> udChgValOnly{0};
    std::array<std::atomic<std::uint64_t>, 3> stageNanos{};
    std::array<std::atomic<std::uint64_t>, 3> stageCounts{};
    std::atomic<std::uint64_t> invalidated{0};
    std::atomic<std::uint64_t> missAllocGen{0};
    std::atomic<std::uint64_t> missWatched{0};
    std::atomic<std::uint64_t> skipCanMemo{0};
    std::atomic<std::uint64_t> skipRegions{0};
    std::atomic<std::uint64_t> skipBytes{0};
    std::atomic<std::uint64_t> skipCap{0};
    std::atomic<std::size_t> totalWatchedBytes{0};
    std::atomic<std::size_t> evictCursor{0};
    std::atomic<bool> evicting{false};
    std::atomic<std::uint64_t> evicted{0};
    std::atomic<std::chrono::steady_clock::rep> nextReport{0};
};

CaptureMemoTable& captureMemoTable() {
    static auto* table = new CaptureMemoTable();
    return *table;
}

std::uint64_t lookupArtifactMask(CaptureMemoTable& table, const void* artifact, std::uint64_t fallback) {
    const auto maskSlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
    std::lock_guard lock(table.maskStripes[maskSlot & (CaptureMemoTable::Stripes - 1u)]);
    const auto& entry = table.artifactMasks[maskSlot];
    return entry.artifact == artifact ? entry.mask : fallback;
}

std::uint64_t updateArtifactMask(CaptureMemoTable& table, const void* artifact, std::uint64_t mask) {
    const auto maskSlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
    std::lock_guard lock(table.maskStripes[maskSlot & (CaptureMemoTable::Stripes - 1u)]);
    auto& entry = table.artifactMasks[maskSlot];
    if (entry.artifact == artifact) entry.mask |= mask;
    else entry = {artifact, mask};
    return entry.mask;
}

void evictCaptureMemo(CaptureMemoTable& table, std::size_t targetBytes) {
    if (table.evicting.exchange(true, std::memory_order_acq_rel)) return;
    struct ResetGuard {
        std::atomic<bool>& flag;
        ~ResetGuard() { flag.store(false, std::memory_order_release); }
    } reset{table.evicting};
    for (int pass = 0; pass < 3 && table.totalWatchedBytes.load(std::memory_order_relaxed) > targetBytes; ++pass) {
        const auto nowClock = table.clock.load(std::memory_order_relaxed);
        for (std::size_t step = 0; step < CaptureMemoTable::Stripes && table.totalWatchedBytes.load(std::memory_order_relaxed) > targetBytes; ++step) {
            const auto stripe = table.evictCursor.fetch_add(1u, std::memory_order_relaxed) & (CaptureMemoTable::Stripes - 1u);
            std::size_t freedBytes = 0;
            std::uint64_t freedEntries = 0;
            std::vector<std::shared_ptr<const CaptureMemoBody>> freed;
            const auto release = [&](CaptureMemoEntry& way) {
                freedBytes += way.watchedBytes;
                ++freedEntries;
                freed.push_back(std::move(way.body));
                way = CaptureMemoEntry{};
            };
            {
                std::lock_guard lock(table.stripes[stripe]);
                for (std::size_t slot = stripe; slot < CaptureMemoTable::Sets; slot += CaptureMemoTable::Stripes) {
                    auto& ways = table.sets[slot];
                    if (pass == 0) {
                        for (auto& way : ways) {
                            if (way.Occupied() && way.Hits() == 0u && way.Used() + 8192u < nowClock) release(way);
                        }
                    } else if (pass == 1) {
                        for (auto& way : ways) {
                            if (way.Occupied() && way.Used() + 65536u < nowClock) release(way);
                        }
                    } else {
                        CaptureMemoEntry* victim = nullptr;
                        for (auto& way : ways) {
                            if (!way.Occupied()) continue;
                            if (victim == nullptr || ((way.Hits() == 0u) != (victim->Hits() == 0u) ? (way.Hits() == 0u) : (way.Used() < victim->Used()))) {
                                victim = &way;
                            }
                        }
                        if (victim != nullptr) release(*victim);
                    }
                }
            }
            if (freedBytes != 0u) table.totalWatchedBytes.fetch_sub(freedBytes, std::memory_order_relaxed);
            if (freedEntries != 0u) table.evicted.fetch_add(freedEntries, std::memory_order_relaxed);
        }
    }
}

bool captureMemoRelocationEnabled() {
    static const bool enabled = std::getenv("APS5_RECODE_NO_CAPTURE_RELOCATE") == nullptr;
    return enabled;
}

bool captureMemoPatchEnabled() {
    static const bool enabled = std::getenv("APS5_RECODE_NO_CAPTURE_PATCH") == nullptr;
    return enabled;
}

struct MemoWatchRow {
    std::uint64_t count = 0;
    std::uint64_t kinds[5] = {};
    std::uint64_t seenBefore = 0;
    std::uint64_t address = 0;
    std::uint64_t size = 0;
    std::uint64_t spans = 0;
};

std::unordered_map<std::uint64_t, MemoWatchRow>& memoWatchRows() {
    static std::unordered_map<std::uint64_t, MemoWatchRow> rows;
    return rows;
}

struct MemoWhyRow {
    std::uint64_t count = 0;
    std::uint64_t changed = 0;
    std::uint64_t asBase = 0;
    std::uint64_t asValue = 0;
    std::uint32_t word = 0;
    std::uint32_t before = 0;
    std::uint32_t after = 0;
    std::uint32_t used = 0;
};

bool memoWhyOn() {
    static const bool on = std::getenv("APS5_RECODE_CAPTURE_MEMO_WHY") != nullptr;
    return on;
}

bool ordinalWhyOn() {
    static const bool on = std::getenv("APS5_RECODE_CAPTURE_ORDINAL_WHY") != nullptr;
    return on;
}

std::atomic<std::uint64_t>& laneFlips() {
    static std::atomic<std::uint64_t> flips{0};
    return flips;
}

struct OrdinalSeen {
    std::vector<std::pair<std::size_t, SpanDigest>> spans;
    std::vector<std::int32_t> bases;
    std::array<std::uint32_t, 64> words{};
    bool hasBytes = false;
    std::vector<std::uint64_t> addresses;
    std::vector<std::vector<std::byte>> bytes;
    std::vector<std::uint64_t> reads;
};

struct OrdinalTable {
    std::mutex mutex;
    std::uint64_t frame = ~std::uint64_t{0};
    std::unordered_map<std::uint64_t, std::uint32_t> uses;
    std::unordered_map<std::uint64_t, OrdinalSeen> previous;
    std::unordered_map<std::uint64_t, OrdinalSeen> current;
    std::array<std::uint64_t, 8> kinds{};
    std::uint64_t differingBytes = 0;
    std::uint64_t differingRelocated = 0;
    std::uint64_t differingAbsolute = 0;
    std::uint64_t spansCompared = 0;
    std::uint64_t ordinalSum = 0;
    std::uint64_t wordsRead = 0;
    std::uint64_t wordsUnread = 0;
    std::uint64_t spansReadDiffer = 0;
    std::uint64_t spansOnlyUnread = 0;
    std::uint64_t missesOnlyUnread = 0;
    std::uint64_t missesCompared = 0;
    std::array<std::array<std::uint32_t, 3>, 6> samples{};
    std::uint32_t sampleAt = 0;
};

OrdinalTable& ordinalTable() {
    static OrdinalTable table;
    return table;
}

std::uint64_t takeOrdinal(const void* artifact, std::uint64_t codeAddress, std::uint32_t stage) {
    std::uint64_t identity = reinterpret_cast<std::uintptr_t>(artifact) * 0x9e3779b97f4a7c15ull;
    identity ^= codeAddress * 0xbf58476d1ce4e5b9ull;
    identity ^= static_cast<std::uint64_t>(stage) * 0x94d049bb133111ebull;
    auto& table = ordinalTable();
    std::lock_guard lock(table.mutex);
    const auto frame = laneFlips().load(std::memory_order_relaxed);
    if (frame != table.frame) {
        table.previous = std::move(table.current);
        table.current.clear();
        table.uses.clear();
        table.frame = frame;
    }
    const auto ordinal = table.uses[identity]++;
    return identity ^ ((static_cast<std::uint64_t>(ordinal) + 1u) * 0xd6e8feb86659fd93ull);
}

void noteOrdinal(std::uint64_t ordinalSlot, const std::vector<WatchedSpan>& watched, const std::array<std::uint32_t, 64>& words, bool miss, const std::vector<ShaderRecompiler::MemoryRegion>* recent = nullptr, const std::vector<std::pair<std::uint64_t, std::int32_t>>* reads = nullptr) {
    OrdinalSeen seen;
    seen.spans.reserve(watched.size());
    seen.bases.reserve(watched.size());
    for (const auto& span : watched) {
        seen.spans.emplace_back(span.size, span.digest);
        seen.bases.push_back(span.baseWord);
    }
    seen.words = words;
    if (recent != nullptr && reads != nullptr) {
        seen.hasBytes = true;
        seen.addresses.reserve(watched.size());
        seen.bytes.resize(watched.size());
        for (std::size_t i = 0; i < watched.size(); ++i) {
            const auto& span = watched[i];
            seen.addresses.push_back(span.address);
            for (const auto& region : *recent) {
                if (span.address >= region.guestAddress && span.address - region.guestAddress + span.size <= region.bytes.size()) {
                    const auto* first = region.bytes.data() + (span.address - region.guestAddress);
                    seen.bytes[i].assign(first, first + span.size);
                    break;
                }
            }
        }
        seen.reads.reserve(reads->size());
        for (const auto& read : *reads) seen.reads.push_back(read.first);
        std::sort(seen.reads.begin(), seen.reads.end());
    }
    auto& table = ordinalTable();
    std::lock_guard lock(table.mutex);
    if (miss) {
        const auto found = table.previous.find(ordinalSlot);
        if (found == table.previous.end()) {
            table.kinds[0]++;
        } else {
            const auto& before = found->second;
            bool sameShape = before.spans.size() == seen.spans.size();
            for (std::size_t i = 0; sameShape && i < seen.spans.size(); ++i) sameShape = before.spans[i].first == seen.spans[i].first;
            if (!sameShape) {
                table.kinds[1]++;
            } else {
                std::size_t differing = 0;
                bool anyReadDiffers = false;
                const bool comparesBytes = before.hasBytes && seen.hasBytes;
                for (std::size_t i = 0; i < seen.spans.size(); ++i) {
                    if (before.spans[i].second == seen.spans[i].second) continue;
                    ++differing;
                    table.differingBytes += seen.spans[i].first;
                    if (seen.bases[i] >= 0) table.differingRelocated++;
                    else table.differingAbsolute++;
                    if (!comparesBytes || before.bytes[i].size() != seen.bytes[i].size() || seen.bytes[i].empty()) continue;
                    bool spanReadDiffers = false;
                    for (std::size_t offset = 0; offset + sizeof(std::uint32_t) <= seen.bytes[i].size(); offset += sizeof(std::uint32_t)) {
                        std::uint32_t oldWord = 0;
                        std::uint32_t newWord = 0;
                        std::memcpy(&oldWord, before.bytes[i].data() + offset, sizeof(oldWord));
                        std::memcpy(&newWord, seen.bytes[i].data() + offset, sizeof(newWord));
                        if (oldWord == newWord) continue;
                        const bool read = std::binary_search(seen.reads.begin(), seen.reads.end(), seen.addresses[i] + offset) || std::binary_search(before.reads.begin(), before.reads.end(), before.addresses[i] + offset);
                        if (read) {
                            table.wordsRead++;
                            spanReadDiffers = true;
                            if ((table.wordsRead & 1023u) == 1u) {
                                table.samples[table.sampleAt % table.samples.size()] = {static_cast<std::uint32_t>(offset), oldWord, newWord};
                                table.sampleAt++;
                            }
                        } else {
                            table.wordsUnread++;
                        }
                    }
                    if (spanReadDiffers) table.spansReadDiffer++;
                    else table.spansOnlyUnread++;
                    anyReadDiffers = anyReadDiffers || spanReadDiffers;
                }
                if (comparesBytes && differing != 0u) {
                    table.missesCompared++;
                    if (!anyReadDiffers) table.missesOnlyUnread++;
                }
                table.spansCompared += seen.spans.size();
                const bool sameWords = before.words == seen.words;
                if (differing == 0u) table.kinds[sameWords ? 2u : 3u]++;
                else if (differing == 1u) table.kinds[4]++;
                else if (differing <= 3u) table.kinds[5]++;
                else table.kinds[6]++;
            }
        }
    } else {
        table.kinds[7]++;
    }
    table.current[ordinalSlot] = std::move(seen);
}

void reportOrdinal() {
    auto& table = ordinalTable();
    std::lock_guard lock(table.mutex);
    const auto& k = table.kinds;
    std::fprintf(stderr, "[recode-capture-ordinal] hits %llu; full captures: no ordinal one frame earlier %llu, other span sizes %llu, same bytes and key words %llu, same bytes other key words %llu, spans differ 1: %llu, 2-3: %llu, 4+: %llu; differing spans %llu relocated %llu absolute (%llu bytes) of %llu compared; %zu programs-ordinals held\n",
                 static_cast<unsigned long long>(k[7]), static_cast<unsigned long long>(k[0]), static_cast<unsigned long long>(k[1]), static_cast<unsigned long long>(k[2]), static_cast<unsigned long long>(k[3]), static_cast<unsigned long long>(k[4]), static_cast<unsigned long long>(k[5]), static_cast<unsigned long long>(k[6]),
                 static_cast<unsigned long long>(table.differingRelocated), static_cast<unsigned long long>(table.differingAbsolute), static_cast<unsigned long long>(table.differingBytes), static_cast<unsigned long long>(table.spansCompared), table.previous.size());
    std::string samples;
    for (std::size_t i = 0; i < table.samples.size() && i < table.sampleAt; ++i) {
        char part[64];
        std::snprintf(part, sizeof(part), " +%x %08x->%08x", table.samples[i][0], table.samples[i][1], table.samples[i][2]);
        samples += part;
    }
    std::fprintf(stderr, "[recode-capture-ordinal] differing words read by the tape %llu, not read %llu; spans with a read word changed %llu, only unread words %llu; misses with only unread words changed %llu of %llu compared; samples%s\n",
                 static_cast<unsigned long long>(table.wordsRead), static_cast<unsigned long long>(table.wordsUnread), static_cast<unsigned long long>(table.spansReadDiffer), static_cast<unsigned long long>(table.spansOnlyUnread), static_cast<unsigned long long>(table.missesOnlyUnread), static_cast<unsigned long long>(table.missesCompared), samples.c_str());
    table.wordsRead = 0;
    table.wordsUnread = 0;
    table.spansReadDiffer = 0;
    table.spansOnlyUnread = 0;
    table.missesOnlyUnread = 0;
    table.missesCompared = 0;
    table.sampleAt = 0;
    table.kinds = {};
    table.differingBytes = 0;
    table.differingRelocated = 0;
    table.differingAbsolute = 0;
    table.spansCompared = 0;
}

std::mutex& memoWhyMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::uint64_t, MemoWhyRow>& memoWhyRows() {
    static std::unordered_map<std::uint64_t, MemoWhyRow> rows;
    return rows;
}

void noteMemoWhy(std::uint64_t codeAddress, std::uint64_t changed, std::uint64_t asBase, std::uint64_t asValue, std::uint32_t word, std::uint32_t before, std::uint32_t after, std::uint32_t used) {
    const auto hash = Downgrades::ProgramHash(codeAddress);
    std::lock_guard lock(memoWhyMutex());
    auto& row = memoWhyRows()[hash];
    row.count++;
    row.changed |= changed;
    row.asBase = asBase;
    row.asValue = asValue;
    row.word = word;
    row.before = before;
    row.after = after;
    row.used = used;
}

void noteMemoWatch(std::uint64_t codeAddress, std::uint32_t kind, std::uint64_t address, std::uint64_t size, std::uint64_t spans, std::uint64_t content) {
    static std::unordered_set<std::uint64_t> contents;
    const auto hash = Downgrades::ProgramHash(codeAddress);
    std::lock_guard lock(memoWhyMutex());
    auto& row = memoWatchRows()[hash];
    row.count++;
    if (kind == 3u && !contents.insert(content).second) row.seenBefore++;
    row.kinds[kind < 5u ? kind : 0u]++;
    row.address = address;
    row.size = size;
    row.spans = spans;
}

void reportMemoWhy() {
    std::vector<std::pair<std::uint64_t, MemoWhyRow>> sorted;
    std::vector<std::pair<std::uint64_t, MemoWatchRow>> watch;
    {
        std::lock_guard lock(memoWhyMutex());
        sorted.assign(memoWhyRows().begin(), memoWhyRows().end());
        memoWhyRows().clear();
        watch.assign(memoWatchRows().begin(), memoWatchRows().end());
        memoWatchRows().clear();
    }
    std::sort(watch.begin(), watch.end(), [](const auto& left, const auto& right) { return left.second.count > right.second.count; });
    for (std::size_t at = 0; at < watch.size() && at < 16; ++at) {
        const auto& row = watch[at].second;
        std::fprintf(stderr, "[recode-capture-memo-why] %016llx invalidated %llu in 10 s: other %llu, base word unusable %llu, GPU write pending %llu, bytes changed %llu (%llu to bytes seen before under the same key), unreadable %llu; last span 0x%llx+0x%llx of %llu watched\n",
                     static_cast<unsigned long long>(watch[at].first), static_cast<unsigned long long>(row.count), static_cast<unsigned long long>(row.kinds[0]), static_cast<unsigned long long>(row.kinds[1]), static_cast<unsigned long long>(row.kinds[2]),
                     static_cast<unsigned long long>(row.kinds[3]), static_cast<unsigned long long>(row.seenBefore), static_cast<unsigned long long>(row.kinds[4]), static_cast<unsigned long long>(row.address), static_cast<unsigned long long>(row.size), static_cast<unsigned long long>(row.spans));
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto& left, const auto& right) { return left.second.count > right.second.count; });
    for (std::size_t at = 0; at < sorted.size() && at < 16; ++at) {
        const auto& row = sorted[at].second;
        std::fprintf(stderr, "[recode-capture-memo-why] %016llx user-data misses %llu in 10 s: %u words used, changed %llx, base %llx, value %llx; last change word %u %08x to %08x\n", static_cast<unsigned long long>(sorted[at].first),
                     static_cast<unsigned long long>(row.count), row.used, static_cast<unsigned long long>(row.changed), static_cast<unsigned long long>(row.asBase), static_cast<unsigned long long>(row.asValue), row.word, row.before, row.after);
    }
}

void maybeReportCaptureMemo(CaptureMemoTable& table) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto due = table.nextReport.load(std::memory_order_relaxed);
    if (now < due || !table.nextReport.compare_exchange_strong(due, now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::seconds(10)).count(), std::memory_order_relaxed)) return;
    if (memoWhyOn()) reportMemoWhy();
    if (ordinalWhyOn()) reportOrdinal();
    {
        std::array<double, 3> average{};
        std::array<std::uint64_t, 3> counts{};
        for (std::size_t outcome = 0; outcome < 3; ++outcome) {
            counts[outcome] = table.stageCounts[outcome].exchange(0, std::memory_order_relaxed);
            const auto nanos = table.stageNanos[outcome].exchange(0, std::memory_order_relaxed);
            average[outcome] = counts[outcome] == 0u ? 0.0 : static_cast<double>(nanos) / static_cast<double>(counts[outcome]) / 1000.0;
        }
        std::fprintf(stderr, "[recode-stage-outcomes] since the last report: memo hits %llu at %.1f us, misses %llu at %.1f us, unmemoized %llu at %.1f us per stage\n", static_cast<unsigned long long>(counts[0]), average[0], static_cast<unsigned long long>(counts[1]), average[1], static_cast<unsigned long long>(counts[2]), average[2]);
    }
    std::fprintf(stderr, "[recode-capture-memo] hits %llu (relocated %llu, patched %llu, %llu of them with another template, patch refused %llu) misses %llu invalidated %llu (allocGen %llu watched %llu) evicted %llu skipped (canMemo %llu regions %llu bytes %llu cap %llu) watched %.1f MiB; missWhy (first %llu ud %llu px %llu vx %llu cs %llu other %llu); udStore (nonRefill %llu valOnly %llu baseVal %llu relocDrop %llu); udChg (baseOnly %llu baseVal %llu valOnly %llu)\n", static_cast<unsigned long long>(table.hits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.relocatedHits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.patchedHits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.patchOtherShape.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.patchRefused.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.misses.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.invalidated.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missAllocGen.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missWatched.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.evicted.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.skipCanMemo.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.skipRegions.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.skipBytes.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.skipCap.load(std::memory_order_relaxed)), static_cast<double>(table.totalWatchedBytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0), static_cast<unsigned long long>(table.missFirstArtifact.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missUserData.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missPixelHash.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missVertexHash.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missComputeHash.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missOtherKey.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udNonRefillable.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udAsValueOnly.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udAsBaseAndValue.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udRelocDropped.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udChgBaseOnly.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udChgBaseVal.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udChgValOnly.load(std::memory_order_relaxed)));
}

ReadLists::StageKey readListKey(const CaptureMemoKey& key) {
    ReadLists::StageKey stageKey;
    stageKey.words = {reinterpret_cast<std::uintptr_t>(key.artifact), key.codeAddress, (static_cast<std::uint64_t>(key.stage) << 32u) | key.pushOffset, (static_cast<std::uint64_t>(key.pushBudget) << 32u) | key.firstUserSgpr, (static_cast<std::uint64_t>(key.waveSize) << 32u) | key.userDataCount, key.pixelHash, key.floatModeBits, key.vertexHash, key.computeHash, 0u, 0u, 0u};
    return stageKey;
}

struct ReadListHit {
    std::shared_ptr<const ReadLists::ReadList> list;
    ReadLists::RunState state;
};

int readListMissRank(ReadLists::Count count) {
    switch (count) {
        case ReadLists::Count::GpuOwned: return 6;
        case ReadLists::Count::Unreadable: return 5;
        case ReadLists::Count::ImageMoved: return 4;
        case ReadLists::Count::Allocations: return 3;
        case ReadLists::Count::KeyChanged: return 2;
        case ReadLists::Count::Ineligible: return 1;
        default: return 0;
    }
}

bool runReadLists(const ReadLists::StageKey& key, std::span<const std::uint32_t> userData, ReadListHit& hit) {
    const auto start = std::chrono::steady_clock::now();
    const auto finish = [&](ReadLists::Count count) {
        ReadLists::Note(count);
        ReadLists::NoteRun(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()));
    };
    ReadLists::Note(ReadLists::Count::Stages);
    const auto found = ReadLists::Lookup(key);
    auto miss = ReadLists::Count::NoList;
    bool guardChanged = false;
    ReadLists::GuestPageCache cache;
    const auto reader = ReadLists::GuestReader(&cache);
    for (std::size_t index = 0; index < found.count; ++index) {
        const auto& list = found.lists[index];
        auto cause = ReadLists::Count::Ineligible;
        if (list->shape != nullptr && list->registeredImages && list->allocationsGeneration != GuestAllocations::GuestAllocationsGeneration_nid_postfix()) {
            cause = ReadLists::Count::Allocations;
        } else if (list->shape != nullptr) {
            cache = {};
            const auto outcome = ReadLists::Run(*list, userData, reader, hit.state, true);
            if (outcome == ReadLists::Outcome::Hit) {
                ReadLists::Touch(*list);
                hit.list = list;
                if (hit.state.changed) ReadLists::Note(ReadLists::Count::PatchedHits);
                finish(ReadLists::Count::Hits);
                return true;
            }
            cause = ReadLists::CountOf(outcome);
            guardChanged = guardChanged || (outcome == ReadLists::Outcome::KeyChanged && hit.state.guardChanged);
        }
        if (readListMissRank(cause) > readListMissRank(miss)) miss = cause;
    }
    if (miss == ReadLists::Count::KeyChanged && guardChanged) ReadLists::Note(ReadLists::Count::GuardChanged);
    finish(miss);
    return false;
}

void takeReadList(const ReadLists::ReadList& list, const ReadLists::RunState& state, StageProgram& stage, std::vector<std::pair<std::uint64_t, std::uint64_t>>& decodeReads) {
    if (state.changed) {
        auto capture = std::make_shared<ShaderRecompiler::ResourceCapture>();
        capture->plan = list.capture->plan;
        capture->source = list.capture->source;
        capture->snapshot = list.capture->snapshot;
        capture->userDataUse.asBase = list.capture->userDataUse.asBase;
        capture->userDataUse.asValue = list.capture->userDataUse.asValue;
        capture->userDataUse.asPlain = list.capture->userDataUse.asPlain;
        ReadLists::Apply(list, state, capture->snapshot);
        ShaderRecompiler::RefillTemplate(*list.templateShape, capture->snapshot, stage.words);
        stage.capture = std::move(capture);
    } else {
        stage.capture = list.capture;
        stage.words = list.words;
    }
    stage.result = list.result;
    stage.variant = list.variant;
    stage.shape = list.templateShape;
    stage.targetMerges = list.targetMerges;
    ReadLists::AppendReads(list, state, decodeReads);
}

void takeReadListHit(const ReadListHit& hit, StageProgram& stage, std::vector<std::pair<std::uint64_t, std::uint64_t>>& decodeReads) {
    takeReadList(*hit.list, hit.state, stage, decodeReads);
}

const char* readListDifference(const StageProgram& listed, const StageProgram& full) {
    if (listed.capture == nullptr || full.capture == nullptr) return "capture presence";
    const auto& a = listed.capture->snapshot;
    const auto& b = full.capture->snapshot;
    if (a.buffers != b.buffers) return "buffer descriptors";
    if (a.knownBuffers != b.knownBuffers) return "known buffers";
    if (a.images != b.images) return "image descriptors";
    if (a.samplers != b.samplers) return "sampler descriptors";
    if (a.flattenedSrt != b.flattenedSrt) return "flattened resource table";
    if (a.userData != b.userData) return "user data";
    if (a.registeredImages != b.registeredImages) return "registered images";
    if (!(a.uniformFill == b.uniformFill)) return "uniform fill";
    if (a.srtPoison.size() != b.srtPoison.size() || a.nullRootReads != b.nullRootReads) return "poisoned reads";
    if (!(a.tables == b.tables)) return "image tables";
    if (listed.result != full.result && (listed.result == nullptr || full.result == nullptr || !(listed.result->spirv.ContentHash() == full.result->spirv.ContentHash()))) return "module";
    if (listed.words.pushConstants != full.words.pushConstants) return "push constants";
    if (listed.words.bindings != full.words.bindings) return "binding words";
    if (listed.words.poisonedSrtReads != full.words.poisonedSrtReads) return "poisoned SRT reads";
    if (listed.targetMerges != full.targetMerges) return "target merges";
    return nullptr;
}

void verifyReadList(const ReadListHit& hit, const StageProgram& full, std::uint64_t codeAddress) {
    StageProgram listed;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> reads;
    takeReadListHit(hit, listed, reads);
    ReadLists::Note(ReadLists::Count::VerifyCompared);
    if (const auto* difference = readListDifference(listed, full); difference != nullptr) {
        ReadLists::Note(ReadLists::Count::VerifyMismatches);
        Downgrades::Note(codeAddress, Downgrades::Kind::ReadListMismatch, hit.state.changed ? 1u : 0u, difference);
    }
}

std::shared_ptr<const ReadLists::ReadList> learnReadList(const ReadLists::StageKey& key, const std::shared_ptr<const ShaderRecompiler::ResourceCapture>& capture, std::span<const ShaderRecompiler::MemoryRegion> memory, const StageProgram& stage, std::uint64_t capturedSerial) {
    const auto refuse = [&](const char* reason, bool compiled) -> std::shared_ptr<const ReadLists::ReadList> {
        if (compiled) ReadLists::NoteCompileRefused(reason);
        else ReadLists::NoteIneligible(reason);
        ReadLists::Store(key, std::make_shared<ReadLists::ReadList>());
        return nullptr;
    };
    if (stage.shape == nullptr || !stage.shape->refillable) return refuse("template not refillable", false);
    if (const auto* reason = ReadLists::Ineligible(capture->snapshot); reason != nullptr) return refuse(reason, false);
    const char* refusal = nullptr;
    const bool gpuTables = stage.variant != nullptr && capture->snapshot.tables.tables.empty() && GpuImages::Served(stage.result.get(), stage.variant->info);
    const auto shape = ReadLists::ShapeFor(capture->plan, static_cast<std::uint32_t>(capture->snapshot.userData.size()), refusal, gpuTables);
    if (shape == nullptr) return refuse(refusal, false);
    auto list = ReadLists::Compile(shape, capture->snapshot.userData, memory, &capture->snapshot, refusal, capturedSerial);
    if (list == nullptr) return refuse(refusal, true);
    list->variant = stage.variant;
    list->capture = capture;
    list->result = stage.result;
    list->templateShape = stage.shape;
    list->words = stage.words;
    list->targetMerges = stage.targetMerges;
    if (!capture->snapshot.registeredImages.empty()) list->registeredImages = true;
    list->allocationsGeneration = capture->snapshot.imageAllocationGeneration;
    ReadLists::Note(ReadLists::Count::Compiles);
    if (!shape->graph.blocks.empty()) ReadLists::Note(ReadLists::Count::Guarded);
    if (gpuTables) {
        if (auto* table = GpuImages::Installed(); table != nullptr) table->NoteEligible(true, false);
    }
    std::shared_ptr<const ReadLists::ReadList> learned = std::move(list);
    ReadLists::Store(key, learned);
    return learned;
}

struct PreparedMemoEntry {
    DriverDetail::SharedCode code;
    std::size_t codeOffset = 0;
    std::uint64_t codeAddress = 0;
    ShaderRecompiler::BindingLayout layout;
    std::shared_ptr<const ShaderRecompiler::SourceHandle> handle;
};

std::array<std::atomic<std::uint64_t>, 65536>& preparedSeen() {
    static auto& table = *new std::array<std::atomic<std::uint64_t>, 65536>{};
    return table;
}

bool shaderPreparedBefore(std::uint64_t keyHash) {
    const auto tag = keyHash != 0u ? keyHash : 1u;
    return preparedSeen()[(tag ^ (tag >> 16u)) & 65535u].load(std::memory_order_relaxed) == tag;
}

void noteShaderPrepared(std::uint64_t keyHash) {
    const auto tag = keyHash != 0u ? keyHash : 1u;
    preparedSeen()[(tag ^ (tag >> 16u)) & 65535u].store(tag, std::memory_order_relaxed);
}

std::shared_ptr<const ShaderRecompiler::SourceHandle> prepareShader(const ShaderRecompiler::RecompileRequest& request, const DriverDetail::ShaderSnapshot& snapshot, std::size_t codeOffset, bool probed,
        std::optional<ShaderRecompiler::PreparedShaderInvocation>& invocation, std::shared_ptr<const DriverDetail::PreparedShaderState::UserDataLink>& linking) {
    const auto prepare = [&] {
        if (request.shader.stage == Stage::Compute && DriverDetail::MayContainSwappc(request.shader.code)) {
            invocation = DriverDetail::InvocationFor(snapshot, codeOffset, request, false, &linking);
            return invocation->Source();
        }
        return ShaderRecompiler::PrepareShader(request);
    };
    const auto prepareWithPause = [&](std::uint64_t keyHash) {
        if (shaderPreparedBefore(keyHash)) return prepare();
        const HostStall::ClockPauseScope clockPause;
        auto handle = prepare();
        if (handle != nullptr) noteShaderPrepared(keyHash);
        if (handle != nullptr && !probed) InterfaceHistory::NoteUse(snapshot, codeOffset, request);
        return handle;
    };
    static const bool enabled = std::getenv("APS5_RECODE_NO_PREPARE_MEMO") == nullptr;
    if (!enabled || probed || !request.useCache || request.shader.code.data() != snapshot.code.data() + codeOffset || request.shader.code.size() != snapshot.code.size() - codeOffset) {
        const std::uint64_t fallbackHash = (request.shader.codeAddress * 0x9e3779b97f4a7c15ull) ^ (static_cast<std::uint64_t>(request.shader.stage) << 56u) ^ (codeOffset * 0x100000001b3ull);
        return prepareWithPause(fallbackHash);
    }
    constexpr std::size_t Slots = 1024;
    struct PreparedMemoCache {
        std::vector<PreparedMemoEntry> entries{Slots};
        std::vector<std::uint64_t> key;
    };
    static FastTls<PreparedMemoCache> memoCacheTls;
    auto& memoCache = memoCacheTls.Get();
    auto& entries = memoCache.entries;
    auto& key = memoCache.key;
    ShaderRecompiler::BuildPreparedShaderKey(request, key);
    std::uint64_t hash = 0xcbf29ce484222325ull ^ reinterpret_cast<std::uintptr_t>(request.shader.code.data());
    for (const auto word : key) hash = (hash ^ word) * 0x100000001b3ull;
    hash = (hash ^ request.layout.pushConstantOffsetBytes ^ (static_cast<std::uint64_t>(request.layout.pushConstantSizeBytes) << 32u)) * 0x100000001b3ull;
    auto& entry = entries[(hash ^ (hash >> 29u)) % Slots];
    const auto& layout = request.layout;
    if (entry.handle != nullptr && entry.code.SharesWith(snapshot.code) && entry.codeOffset == codeOffset && entry.codeAddress == request.shader.codeAddress && entry.layout.descriptorSet == layout.descriptorSet && entry.layout.firstBinding == layout.firstBinding && entry.layout.pushConstantOffsetBytes == layout.pushConstantOffsetBytes && entry.layout.pushConstantSizeBytes == layout.pushConstantSizeBytes && entry.handle->staticKey == key) return entry.handle;
    auto handle = prepareWithPause(hash);
    if (!invocation && handle != nullptr && handle->artifact != nullptr && handle->staticKey == key) entry = {snapshot.code, codeOffset, request.shader.codeAddress, layout, handle};
    return handle;
}

std::optional<SpanDigest> trackedDigest(std::uint64_t address, std::size_t bytes) {
    std::array<std::byte, 512> small;
    std::vector<std::byte> large;
    if (bytes > small.size()) large.resize(bytes);
    const auto out = bytes > small.size() ? std::span<std::byte>(large) : std::span<std::byte>(small).first(bytes);
    if (TableUpdates::Read(address, bytes, out) == TableUpdates::Cover::All) return digestBytes(out.data(), bytes);
    auto& core = MemoryCore::Get();
    if (core.Written().Any(address, bytes) || !core.Pages().NoGpuOwnedIn(address, bytes) || !MemoryCore::TryCopyGuest(address, out.data(), bytes)) return std::nullopt;
    static_cast<void>(TableUpdates::Read(address, bytes, out));
    return digestBytes(out.data(), bytes);
}

template <typename Lap>
bool materializeStage(const ProgramInputs& inputs, ShaderRecompiler::RecompileRequest& request, const DriverDetail::ShaderSnapshot& snapshot, std::size_t codeOffset, std::uint32_t budget, ShaderMemory& shaderMemory, ProgramSet& out, const Lap& lap, StageProgram& stage, std::string& reason) {
    const ProbeScope probe(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t));
    struct OutcomeTimer {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        std::size_t outcome = 2;
        ~OutcomeTimer() {
            auto& table = captureMemoTable();
            table.stageNanos[outcome].fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
            table.stageCounts[outcome].fetch_add(1, std::memory_order_relaxed);
        }
    } outcomeTimer;
    GpuImages::Apply(request, snapshot.codeAddress + codeOffset * sizeof(std::uint32_t));
    std::optional<ShaderRecompiler::PreparedShaderInvocation> prepared;
    std::shared_ptr<const DriverDetail::PreparedShaderState::UserDataLink> linking;
    const auto source = prepareShader(request, snapshot, codeOffset, probe.Active(), prepared, linking);
    lap(PhaseVariant);
    if (source == nullptr || source->artifact == nullptr) {
        reason = "compiled variant not reachable";
        return false;
    }
    const bool gpuTables = source->artifact->artifact.bindlessHeap && ShaderRecompiler::ResourceMaterializer::BindlessServesTables(source->artifact->info.info, source->artifact->info.stage);
    if (!tablesRouted() && !gpuTables && usesSamplerTables(source->artifact->info.info)) {
        reason = "sampler tables";
        return false;
    }
    if (!tablesRouted() && !gpuTables && usesImageTables(source->artifact->info.info)) {
        reason = "image tables";
        return false;
    }
    scalarCensus(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t), std::span(snapshot.code).subspan(codeOffset));
    static const bool dumpsRequests = std::getenv("APS5_DUMP_SHADERS") != nullptr;
    static const char* const dumpRequestsFolder = std::getenv("APS5_RECODE_DUMP_REQUESTS");
    static const char* const untemplated = std::getenv("APS5_RECODE_NO_TEMPLATES");
    const bool templateRefused = untemplated != nullptr && *untemplated != '\0' && Downgrades::ListedHash(untemplated, Downgrades::ProgramHash(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t)));
    const std::uint32_t usedUserData = std::min<std::uint32_t>(static_cast<std::uint32_t>(request.context.userData.size()), source->artifact->info.userDataCount);
    const std::uint64_t allUsedMask = usedUserData >= 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << usedUserData) - 1u);
    const bool canMemo = !prepared && captureMemoEnabled() && !probe.Active() && !dumpsRequests && (dumpRequestsFolder == nullptr || *dumpRequestsFolder == '\0') && !templateRefused && inputs.templates != nullptr && !inputs.verifyTemplates && usedUserData <= 64u;
    CaptureMemoKey memoKey;
    std::size_t memoSlot = 0;
    std::uint64_t ordinalSlot = 0;
    const auto readMode = canMemo ? ReadLists::CurrentMode() : ReadLists::Mode::Off;
    ReadLists::StageKey readKey;
    static FastTls<ReadListHit> readHitTls;
    auto& readHit = readHitTls.Get();
    readHit.list.reset();
    if (canMemo) {
        auto& table = captureMemoTable();
        const std::uint64_t lookupMask = lookupArtifactMask(table, source->artifact.get(), allUsedMask) & allUsedMask;
        memoKey.artifact = source->artifact.get();
        memoKey.codeAddress = snapshot.codeAddress + codeOffset * sizeof(std::uint32_t);
        memoKey.stage = static_cast<std::uint32_t>(request.shader.stage);
        memoKey.pushOffset = request.layout.pushConstantOffsetBytes;
        memoKey.pushBudget = request.layout.pushConstantSizeBytes;
        memoKey.firstUserSgpr = request.context.userDataBaseRegister;
        memoKey.waveSize = request.context.waveSize;
        memoKey.userDataCount = usedUserData;
        memoKey.userDataMask = lookupMask;
        for (std::uint32_t i = 0; i < usedUserData; ++i) {
            memoKey.userData[i] = ((lookupMask >> i) & 1u) != 0u ? request.context.userData[i] : 0u;
        }
        if (request.context.pixel.has_value()) {
            std::uint64_t pixelHash = 14695981039346656037ull;
            const auto mix = [&](std::uint64_t value) {
                pixelHash ^= value;
                pixelHash *= 1099511628211ull;
            };
            mix(request.context.pixel->targetMerges.size());
            for (const auto& merge : request.context.pixel->targetMerges) {
                for (const auto word : merge.descriptor) mix(word);
            }
            memoKey.pixelHash = pixelHash;
        }
        if (request.context.floatMode.has_value()) {
            const auto& mode = *request.context.floatMode;
            memoKey.floatModeBits = static_cast<std::uint64_t>(mode.floatMode) | (mode.dx10Clamp ? (std::uint64_t{1} << 32u) : 0u) | (mode.ieeeMode ? (std::uint64_t{1} << 33u) : 0u) | (mode.fp16Overflow ? (std::uint64_t{1} << 34u) : 0u) | (std::uint64_t{1} << 35u);
        }
        if (request.context.vertex.has_value()) memoKey.vertexHash = VertexFormatHash(*request.context.vertex);
        if (request.context.compute.has_value()) {
            std::uint64_t computeHash = 14695981039346656037ull;
            const auto mix = [&](std::uint64_t value) {
                computeHash ^= value;
                computeHash *= 1099511628211ull;
            };
            for (const auto threads : request.context.compute->partialThreads) mix(threads);
            memoKey.computeHash = computeHash;
        }
        if (readMode != ReadLists::Mode::Off) {
            readKey = readListKey(memoKey);
            if (runReadLists(readKey, request.context.userData, readHit) && readMode == ReadLists::Mode::On) {
                takeReadListHit(readHit, stage, out.decodeReads);
                stage.readList = readHit.state.imageMoved ? ReadLists::CloneWithState(*readHit.list, readHit.state, stage.capture, stage.words) : std::move(readHit.list);
                outcomeTimer.outcome = 0;
                lap(PhasePrepare);
                lap(PhaseCapture);
                lap(PhaseMaterialize);
                return true;
            }
        }
        memoSlot = static_cast<std::size_t>(hashCaptureMemoKey(memoKey) & (CaptureMemoTable::Sets - 1u));
        if (readMode != ReadLists::Mode::Verify) {
        if (ordinalWhyOn()) ordinalSlot = takeOrdinal(memoKey.artifact, memoKey.codeAddress, memoKey.stage);
        std::array<std::shared_ptr<const CaptureMemoBody>, CaptureMemoTable::Ways> bodies;
        {
            std::lock_guard lock(table.stripes[memoSlot & (CaptureMemoTable::Stripes - 1u)]);
            const auto& ways = table.sets[memoSlot];
            for (std::size_t way = 0; way < ways.size(); ++way) {
                if (ways[way].Occupied() && ways[way].key == memoKey) bodies[way] = ways[way].body;
            }
        }
        bool foundKey = false;
        bool lastAllocMatched = true;
        std::uint32_t failKind = 0;
        std::uint64_t failAddress = 0;
        std::uint64_t failSize = 0;
        std::uint64_t failSpans = 0;
        std::uint64_t failContent = 0;
        const auto relocatedAddress = [&](const WatchedSpan& span, bool& relocated) -> std::optional<std::uint64_t> {
            if (span.baseWord < 0) return span.address;
            const auto wordIndex = static_cast<std::uint32_t>(span.baseWord);
            if (wordIndex >= request.context.userData.size()) return std::nullopt;
            const std::uint32_t newVal = request.context.userData[wordIndex];
            if (newVal == 0u || newVal > 0xfffe0000u || (newVal & 3u) != (span.baseValue & 3u)) return std::nullopt;
            if (newVal == span.baseValue) return span.address;
            relocated = true;
            return span.address - static_cast<std::uint64_t>(span.baseValue & ~std::uint32_t{3}) + static_cast<std::uint64_t>(newVal & ~std::uint32_t{3});
        };
        for (const auto& body : bodies) {
            if (body == nullptr) continue;
            const auto& entry = *body;
            foundKey = true;
            entry.used.store(table.clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            const bool allocMatched = entry.capture->snapshot.registeredImages.empty() ||
                                      entry.allocationsGeneration == GuestAllocations::GuestAllocationsGeneration_nid_postfix();
            bool matched = allocMatched;
            std::uint64_t currentShared = 0;
            bool anyRelocated = false;
            if (matched) {
                auto& core = MemoryCore::Get();
                const auto& written = core.Written();
                const auto& pages = core.Pages();
                const bool anyWritten = !written.Empty();
                const auto& events = Events::Shared();
                currentShared = events.Serial();
                const bool noPendingFaults = currentShared != 0u && !pages.HasPendingFaults();
                const auto verifiedSerial = entry.verifiedSerial.load(std::memory_order_relaxed);
                const bool sameSerial = noPendingFaults && verifiedSerial == currentShared;
                for (std::size_t index = 0; index < entry.watched.size(); ++index) {
                    const auto& span = entry.watched[index];
                    auto& seen = entry.marks[index];
                    const auto liveAddress = relocatedAddress(span, anyRelocated);
                    failAddress = liveAddress.value_or(span.address);
                    failSize = span.size;
                    failSpans = entry.watched.size();
                    if (!liveAddress.has_value()) {
                        failKind = 1;
                        matched = false;
                        break;
                    }
                    if (TableUpdates::Tracks(*liveAddress, span.size)) {
                        const auto stamp = TableUpdates::Stamp(*liveAddress, span.size);
                        const auto mark = seen.mark.load(std::memory_order_relaxed);
                        if (stamp != 0u && mark == SpanMark::Of(stamp, *liveAddress)) continue;
                        const bool stamped = stamp != 0u && mark != 0u && (seen.link.load(std::memory_order_relaxed) ^ mark) == *liveAddress;
                        const bool exact = stamped && (*liveAddress | span.size) % TableUpdates::History::BlockBytes == 0u;
                        const auto seenDigest = exact ? std::nullopt : trackedDigest(*liveAddress, span.size);
                        if (seenDigest == span.digest) {
                            seen.Set(stamp, *liveAddress);
                            continue;
                        }
                        failKind = 3;
                        matched = false;
                        break;
                    }
                    if ((anyWritten && written.Any(*liveAddress, span.size)) || !pages.NoGpuOwnedIn(*liveAddress, span.size)) {
                        failKind = 2;
                        matched = false;
                        break;
                    }
                    if (*liveAddress == span.address && noPendingFaults && (sameSerial || (verifiedSerial != 0u && !events.ChangedSince(*liveAddress, span.size, verifiedSerial))) && pages.QuietIn(*liveAddress, span.size)) continue;
                    const void* live = GuestMemory::OwnStoreTarget(*liveAddress, span.size);
                    if (live == nullptr || digestBytes(live, span.size) != span.digest) {
                        failKind = live == nullptr ? 4 : 3;
                        if (live != nullptr && memoWhyOn()) failContent = ((digestBytes(live, span.size).lo + digestBytes(live, span.size).hi) ^ (static_cast<std::uint64_t>(memoSlot) << 40u) ^ reinterpret_cast<std::uintptr_t>(memoKey.artifact)) * 0x9e3779b97f4a7c15ull + (&span - entry.watched.data());
                        matched = false;
                        break;
                    }
                }
            }
            std::shared_ptr<ShaderRecompiler::ResourceCapture> patched;
            std::shared_ptr<const ShaderRecompiler::ResultTemplate> patchedShape;
            ShaderRecompiler::TemplateWords patchedWords;
            if (matched && entry.patchWords != 0u) {
                bool differs = false;
                const auto& stored = entry.capture->snapshot.userData;
                for (std::uint32_t word = 0; word < usedUserData && word < stored.size(); ++word) {
                    if (((entry.patchWords >> word) & 1u) != 0u && stored[word] != request.context.userData[word]) differs = true;
                }
                if (differs) {
                    bool usable = false;
                    try {
                        patched = std::make_shared<ShaderRecompiler::ResourceCapture>();
                        if (ShaderRecompiler::RepatchUserWords(*entry.capture, std::span<const std::uint32_t>(request.context.userData.data(), request.context.userData.size()), entry.patchWords, *patched)) {
                            const auto invocation = DriverDetail::InvocationFor(snapshot, codeOffset, request, false);
                            const auto key = invocation.TemplateKey(*patched);
                            patchedShape = key == entry.templateKey ? entry.shape : inputs.templates->Find(key);
                            if (patchedShape != nullptr && patchedShape->refillable) {
                                ShaderRecompiler::RefillTemplate(*patchedShape, patched->snapshot, patchedWords);
                                usable = true;
                                if (key != entry.templateKey) table.patchOtherShape.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    } catch (const std::exception&) {
                        usable = false;
                    }
                    if (!usable) {
                        patched.reset();
                        patchedShape.reset();
                        matched = false;
                        table.patchRefused.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            if (matched) {
                entry.hitCount.fetch_add(1u, std::memory_order_relaxed);
                if (!anyRelocated) entry.verifiedSerial.store(currentShared, std::memory_order_relaxed);
                table.hits.fetch_add(1, std::memory_order_relaxed);
                if (anyRelocated) table.relocatedHits.fetch_add(1, std::memory_order_relaxed);
                if (patched != nullptr) table.patchedHits.fetch_add(1, std::memory_order_relaxed);
                maybeReportCaptureMemo(table);
                const bool repatched = patched != nullptr;
                stage.capture = repatched ? std::shared_ptr<const ShaderRecompiler::ResourceCapture>(std::move(patched)) : entry.capture;
                stage.result = repatched ? patchedShape->result : entry.result;
                stage.variant = source->artifact;
                stage.shape = repatched ? patchedShape : entry.shape;
                stage.words = repatched ? std::move(patchedWords) : entry.words;
                if (stage.shape != nullptr && stage.shape->refillable && !stage.shape->userWords.empty()) {
                    if (stage.shape->pushData) {
                        for (std::size_t word = 0; word < stage.shape->userWords.size(); ++word) {
                            const auto ud = stage.shape->userWords[word];
                            if (ud < request.context.userData.size() && (word + 1u) * sizeof(std::uint32_t) <= stage.words.pushConstants.size()) {
                                std::memcpy(stage.words.pushConstants.data() + word * sizeof(std::uint32_t), &request.context.userData[ud], sizeof(std::uint32_t));
                            }
                        }
                    } else {
                        for (auto& [position, words] : stage.words.bindings) {
                            if (position != stage.shape->shaderData) continue;
                            for (std::size_t word = 0; word < stage.shape->userWords.size(); ++word) {
                                const auto ud = stage.shape->userWords[word];
                                if (ud < request.context.userData.size() && word < words.size()) words[word] = request.context.userData[ud];
                            }
                            break;
                        }
                    }
                }
                stage.targetMerges = entry.targetMerges;
                outcomeTimer.outcome = 0;
                if (ordinalSlot != 0u) noteOrdinal(ordinalSlot, entry.watched, memoKey.userData, false);
                for (const auto& span : entry.watched) {
                    bool unusedRelocated = false;
                    const auto liveAddress = relocatedAddress(span, unusedRelocated);
                    out.decodeReads.emplace_back(liveAddress.value_or(span.address), span.size);
                }
                lap(PhasePrepare);
                lap(PhaseCapture);
                lap(PhaseMaterialize);
                return true;
            }
            lastAllocMatched = allocMatched;
            if (entry.relocatableMask != 0u) continue;
            break;
        }
        if (foundKey) {
            outcomeTimer.outcome = 1;
            table.invalidated.fetch_add(1, std::memory_order_relaxed);
            if (memoWhyOn()) noteMemoWatch(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t), failKind, failAddress, failSize, failSpans, failContent);
            if (!lastAllocMatched) table.missAllocGen.fetch_add(1, std::memory_order_relaxed);
            else table.missWatched.fetch_add(1, std::memory_order_relaxed);
        } else {
            outcomeTimer.outcome = 1;
            table.misses.fetch_add(1, std::memory_order_relaxed);
            const auto whySlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(memoKey.artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
            std::lock_guard whyLock(table.maskStripes[whySlot & (CaptureMemoTable::Stripes - 1u)]);
            auto& prev = table.lastArtifactKey[whySlot];
            if (prev.artifact != memoKey.artifact) table.missFirstArtifact.fetch_add(1, std::memory_order_relaxed);
            else if (prev.userDataCount != memoKey.userDataCount || prev.userDataMask != memoKey.userDataMask || prev.userData != memoKey.userData) {
                table.missUserData.fetch_add(1, std::memory_order_relaxed);
                std::uint64_t diffMask = 0;
                const auto limit = std::min(prev.userDataCount, memoKey.userDataCount);
                for (std::uint32_t i = 0; i < limit && i < 64u; ++i) {
                    if (prev.userData[i] != memoKey.userData[i]) diffMask |= (std::uint64_t{1} << i);
                }
                const auto b = table.lastAsBase[whySlot];
                const auto v = table.lastAsValue[whySlot];
                if ((diffMask & b & ~v) != 0u) table.udChgBaseOnly.fetch_add(1, std::memory_order_relaxed);
                if ((diffMask & b & v) != 0u) table.udChgBaseVal.fetch_add(1, std::memory_order_relaxed);
                if ((diffMask & ~b & v) != 0u) table.udChgValOnly.fetch_add(1, std::memory_order_relaxed);
                if (memoWhyOn() && diffMask != 0u) {
                    const auto word = static_cast<std::uint32_t>(std::countr_zero(diffMask));
                    noteMemoWhy(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t), diffMask, b, v, word, prev.userData[word], memoKey.userData[word], usedUserData);
                }
            }
            else if (prev.pixelHash != memoKey.pixelHash) table.missPixelHash.fetch_add(1, std::memory_order_relaxed);
            else if (prev.vertexHash != memoKey.vertexHash) table.missVertexHash.fetch_add(1, std::memory_order_relaxed);
            else if (prev.computeHash != memoKey.computeHash) table.missComputeHash.fetch_add(1, std::memory_order_relaxed);
            else table.missOtherKey.fetch_add(1, std::memory_order_relaxed);
            prev = memoKey;
        }
        maybeReportCaptureMemo(table);
        }
    }
    const bool preparedEarly = prepared.has_value();
    if (!prepared) prepared = DriverDetail::InvocationFor(snapshot, codeOffset, request, false);
    auto& invocation = *prepared;
    lap(PhasePrepare);
    const auto capturedSerial = Events::Shared().Serial();
    const auto capturedChanges = TableUpdates::Changes();
    const auto capture = DriverDetail::CaptureInvocation(shaderMemory, snapshot, codeOffset, request, invocation, preparedEarly ? &linking : nullptr);
    if (linking != nullptr) {
        for (const auto& dependency : linking->dependencies) {
            for (const auto& [address, count] : dependency->runs) out.decodeReads.emplace_back(address, count * sizeof(std::uint32_t));
        }
    }
    lap(PhaseCapture);
    out.memory = shaderMemory.Regions();
    request.context.memory = out.memory;
    if (dumpsRequests) static_cast<void>(DriverDetail::Driver::dumpRequest(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t), request));
    if (dumpRequestsFolder != nullptr && *dumpRequestsFolder != '\0') {
        static const char* const listed = std::getenv("APS5_RECODE_DUMP_REQUEST_PROGRAMS");
        const auto hash = Downgrades::ProgramHash(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t));
        if (listed != nullptr && Downgrades::ListedHash(listed, hash)) {
            static std::mutex mutex;
            static std::set<std::uint64_t> written;
            std::lock_guard lock(mutex);
            if (written.insert(hash).second) {
                char name[512];
                std::snprintf(name, sizeof(name), "%s/request-%016llx.req", dumpRequestsFolder, static_cast<unsigned long long>(hash));
                if (auto* file = std::fopen(name, "wb"); file != nullptr) {
                    const auto text = ShaderRecompiler::RequestSerializer{}.Serialize(request);
                    std::fwrite(text.data(), 1, text.size(), file);
                    std::fclose(file);
                }
            }
        }
    }
    std::shared_ptr<const ShaderRecompiler::RecompileResult> result;
    std::shared_ptr<const ShaderRecompiler::ResultTemplate> shape;
    ShaderRecompiler::TemplateWords words;
    std::uint64_t templateKey = 0;
    if (inputs.templates != nullptr && !probe.Active() && !templateRefused) {
        const auto key = invocation.TemplateKey(*capture);
        templateKey = key;
        shape = inputs.templates->Find(key);
        const bool stale = shape != nullptr && !shape->refillable && shape->snapshotKey != invocation.TemplateSnapshotKey(*capture);
        if (shape == nullptr || stale) {
            const HostStall::ClockPauseScope clockPause;
            noteTemplateMiss(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t), capture->snapshot, invocation.Request());
            const auto built = invocation.BuildTemplate(*capture);
            inputs.templates->CountBuild(stale);
            shape = inputs.templates->Store(key, built, stale);
            if (shape != built && !shape->refillable && shape->snapshotKey != invocation.TemplateSnapshotKey(*capture)) shape = built;
            reportLargeTemplate(*shape);
            reportModuleFork(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t), *shape, capture->snapshot);
        }
        result = shape->result;
        if (shape->refillable) {
            ShaderRecompiler::RefillTemplate(*shape, capture->snapshot, words);
        } else {
            words.pushConstants = result->pushConstants;
            words.poisonedSrtReads = result->poisonedSrtReads;
        }
        if (inputs.verifyTemplates) {
            const auto full = invocation.MaterializeUnshared(*capture);
            const auto* difference = ShaderRecompiler::TemplateWordsDifference(*shape, words, *full);
            const bool moduleDiffers = full != nullptr && result != nullptr && !(full->spirv.ContentHash() == result->spirv.ContentHash());
            if (difference != nullptr || moduleDiffers) {
                out.templateMismatches++;
                out.templateMismatch = difference != nullptr ? difference : "module";
                Downgrades::Note(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t), Downgrades::Kind::TemplateMismatch, moduleDiffers ? 1u : 0u, difference != nullptr ? difference : "template module differs from a full materialize");
            }
        }
    } else {
        result = invocation.Materialize(*capture);
        if (result != nullptr) {
            words.pushConstants = result->pushConstants;
            words.poisonedSrtReads = result->poisonedSrtReads;
        }
    }
    lap(PhaseMaterialize);
    const auto recent = shaderMemory.TakeRecentRegions();
    if (result == nullptr) {
        reason = "materialize failed";
        return false;
    }
    if (!capture->snapshot.tables.nested.empty()) {
        reason = "nested image tables";
        return false;
    }
    if (result->pushConstants.size() > budget) {
        reason = "push constants past the stage budget";
        return false;
    }
    stage.capture = capture;
    stage.result = std::move(result);
    stage.variant = preparedEarly ? invocation.Source()->artifact : source->artifact;
    stage.shape = std::move(shape);
    stage.words = std::move(words);
    stage.targetMerges.clear();
    if (request.context.pixel && std::ranges::any_of(source->artifact->info.info.images, [](const ShaderRecompiler::ImageResource& image) { return image.targetMerge; })) {
        for (const auto& merge : request.context.pixel->targetMerges) stage.targetMerges.push_back(merge.descriptor);
    }
    if (readMode != ReadLists::Mode::Off) {
        if (readHit.list != nullptr) {
            verifyReadList(readHit, stage, snapshot.codeAddress + codeOffset * sizeof(std::uint32_t));
            readHit.list.reset();
        }
        stage.readList = learnReadList(readKey, capture, out.memory, stage, capturedSerial);
    }
    if (!canMemo) {
        captureMemoTable().skipCanMemo.fetch_add(1, std::memory_order_relaxed);
    } else if (capture->snapshot.tables.nested.empty()) {
        if (recent.size() > 512u) {
            captureMemoTable().skipRegions.fetch_add(1, std::memory_order_relaxed);
        } else {
            const std::uint64_t plain = captureMemoPatchEnabled() ? (capture->userDataUse.asPlain & ~capture->userDataUse.asValue & allUsedMask) : 0u;
            const std::uint64_t asValue = capture->userDataUse.asValue | (captureMemoPatchEnabled() ? 0u : capture->userDataUse.asPlain);
            const std::uint64_t rawReloc = ((capture->userDataUse.asBase | plain) & ~asValue) & allUsedMask;
            std::uint64_t relocatable = (captureMemoRelocationEnabled() && stage.shape != nullptr && stage.shape->refillable) ? rawReloc : 0u;
            std::vector<std::pair<std::uint64_t, std::int32_t>> reads;
            if (relocatable != 0u) {
                reads = capture->userDataUse.reads;
                std::sort(reads.begin(), reads.end());
                reads.erase(std::unique(reads.begin(), reads.end()), reads.end());
                const auto covered = [&](std::uint64_t address) {
                    return std::any_of(recent.begin(), recent.end(), [&](const ShaderRecompiler::MemoryRegion& region) {
                        return address >= region.guestAddress && address - region.guestAddress + sizeof(std::uint32_t) <= region.bytes.size();
                    });
                };
                const auto drop = [&](std::int32_t origin) {
                    if (origin >= 0) relocatable &= ~(std::uint64_t{1} << origin);
                };
                for (std::size_t i = 0; i < reads.size(); ++i) {
                    if (i + 1 < reads.size() && reads[i].first == reads[i + 1].first) {
                        drop(reads[i].second);
                        drop(reads[i + 1].second);
                    }
                    const auto origin = reads[i].second;
                    if (origin >= 0 && ((reads[i].first & 3u) != 0u || !covered(reads[i].first) || static_cast<std::uint32_t>(origin) >= usedUserData || request.context.userData[static_cast<std::uint32_t>(origin)] == 0u || request.context.userData[static_cast<std::uint32_t>(origin)] > 0xfffe0000u)) {
                        drop(origin);
                    }
                }
            }
            std::vector<WatchedSpan> watched;
            watched.reserve(recent.size());
            for (const auto& region : recent) {
                if (region.bytes.empty()) continue;
                if (relocatable == 0u || (region.bytes.size() & 3u) != 0u) {
                    watched.push_back(WatchedSpan{region.guestAddress, region.bytes.size(), digestBytes(region.bytes.data(), region.bytes.size()), -1, 0u});
                    continue;
                }
                DriverDetail::ForEachRelocationRun(region.guestAddress, region.bytes.size() / sizeof(std::uint32_t), reads, relocatable, [&](std::size_t first, std::size_t last, std::int8_t origin) {
                    const auto byteOffset = first * sizeof(std::uint32_t);
                    const auto byteSize = (last - first) * sizeof(std::uint32_t);
                    const auto baseVal = origin >= 0 ? request.context.userData[static_cast<std::uint32_t>(origin)] : 0u;
                    watched.push_back(WatchedSpan{region.guestAddress + byteOffset, byteSize, digestBytes(region.bytes.data() + byteOffset, byteSize), origin, baseVal});
                });
            }
            auto marks = std::make_unique<SpanMark[]>(watched.size());
            for (std::size_t index = 0; index < watched.size(); ++index) {
                const auto& span = watched[index];
                if (!TableUpdates::Tracks(span.address, span.size) || TableUpdates::Changes() != capturedChanges) continue;
                const auto stamp = TableUpdates::Stamp(span.address, span.size);
                marks[index].Set(TableUpdates::Changes() == capturedChanges ? stamp : 0u, span.address);
            }
            const std::size_t storedBytes = watched.size() * sizeof(WatchedSpan);
            auto& table = captureMemoTable();
            if (stage.shape == nullptr || !stage.shape->refillable) {
                table.udNonRefillable.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (((capture->userDataUse.asValue | capture->userDataUse.asPlain) & ~capture->userDataUse.asBase & allUsedMask) != 0u) table.udAsValueOnly.fetch_add(1, std::memory_order_relaxed);
                if (((capture->userDataUse.asValue | capture->userDataUse.asPlain) & capture->userDataUse.asBase & allUsedMask) != 0u) table.udAsBaseAndValue.fetch_add(1, std::memory_order_relaxed);
                if ((rawReloc & ~relocatable) != 0u) table.udRelocDropped.fetch_add(1, std::memory_order_relaxed);
            }
            const std::uint64_t entryMask = (stage.shape != nullptr && stage.shape->refillable) ? (((capture->userDataUse.asBase | capture->userDataUse.asValue | capture->userDataUse.asPlain) & ~relocatable) & allUsedMask) : allUsedMask;
            const std::uint64_t effectiveMask = updateArtifactMask(table, source->artifact.get(), entryMask) & allUsedMask;
            {
                const auto whySlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(source->artifact.get()) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
                std::lock_guard whyLock(table.maskStripes[whySlot & (CaptureMemoTable::Stripes - 1u)]);
                table.lastAsBase[whySlot] = capture->userDataUse.asBase;
                table.lastAsValue[whySlot] = capture->userDataUse.asValue;
            }
            if (effectiveMask != memoKey.userDataMask) {
                memoKey.userDataMask = effectiveMask;
                for (std::uint32_t i = 0; i < usedUserData; ++i) {
                    memoKey.userData[i] = ((effectiveMask >> i) & 1u) != 0u ? request.context.userData[i] : 0u;
                }
                memoSlot = static_cast<std::size_t>(hashCaptureMemoKey(memoKey) & (CaptureMemoTable::Sets - 1u));
            }
            if (ordinalSlot != 0u) noteOrdinal(ordinalSlot, watched, memoKey.userData, true, &recent, &capture->userDataUse.reads);
            if (table.totalWatchedBytes.load(std::memory_order_relaxed) + storedBytes > CaptureMemoTable::MaxTotalWatchedBytes) {
                evictCaptureMemo(table, (CaptureMemoTable::MaxTotalWatchedBytes * 3u) / 4u);
            }
            auto body = std::make_shared<CaptureMemoBody>();
            body->used.store(table.clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            body->allocationsGeneration = capture->snapshot.registeredImages.empty() ? std::uint64_t{0} : GuestAllocations::GuestAllocationsGeneration_nid_postfix();
            body->verifiedSerial.store(capturedSerial, std::memory_order_relaxed);
            body->relocatableMask = relocatable;
            body->patchWords = relocatable & plain;
            body->templateKey = templateKey;
            body->watched = std::move(watched);
            body->marks = std::move(marks);
            body->capture = stage.capture;
            body->result = stage.result;
            body->shape = stage.shape;
            body->words = stage.words;
            body->targetMerges = stage.targetMerges;
            std::shared_ptr<const CaptureMemoBody> replaced;
            {
                std::lock_guard lock(table.stripes[memoSlot & (CaptureMemoTable::Stripes - 1u)]);
                auto& ways = table.sets[memoSlot];
                const auto sameWatchedStructure = [&](const CaptureMemoBody& other) {
                    return std::ranges::equal(other.watched, body->watched, [](const WatchedSpan& left, const WatchedSpan& right) { return left.size == right.size && left.baseWord == right.baseWord && left.digest == right.digest; });
                };
                CaptureMemoEntry* target = nullptr;
                for (auto& way : ways) {
                    if (way.Occupied() && way.key == memoKey && (relocatable == 0u || (way.body->relocatableMask == relocatable && sameWatchedStructure(*way.body)))) {
                        target = &way;
                        break;
                    }
                    if (!way.Occupied() && target == nullptr) target = &way;
                }
                if (target == nullptr) {
                    target = &ways[0];
                    for (std::size_t i = 1; i < CaptureMemoTable::Ways; ++i) {
                        if ((ways[i].Hits() == 0u) != (target->Hits() == 0u) ? (ways[i].Hits() == 0u) : (ways[i].Used() < target->Used())) target = &ways[i];
                    }
                }
                const std::size_t oldBytes = target->Occupied() ? target->watchedBytes : 0u;
                const std::size_t currentTotal = table.totalWatchedBytes.load(std::memory_order_relaxed);
                if (currentTotal - oldBytes + storedBytes > CaptureMemoTable::MaxTotalWatchedBytes) {
                    table.skipCap.fetch_add(1, std::memory_order_relaxed);
                } else {
                    if (storedBytes >= oldBytes) table.totalWatchedBytes.fetch_add(storedBytes - oldBytes, std::memory_order_relaxed);
                    else table.totalWatchedBytes.fetch_sub(oldBytes - storedBytes, std::memory_order_relaxed);
                    replaced = std::exchange(target->body, std::move(body));
                    target->watchedBytes = storedBytes;
                    target->key = memoKey;
                }
            }
            {
                const auto whySlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(memoKey.artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
                std::lock_guard whyLock(table.maskStripes[whySlot & (CaptureMemoTable::Stripes - 1u)]);
                table.lastArtifactKey[whySlot] = memoKey;
            }
        }
    }
    return true;
}

}

std::pair<std::uint64_t, std::uint64_t> KnownBufferSpan(const ShaderRecompiler::KnownBuffer& known, const ShaderRecompiler::DescriptorValue& value) {
    if (known.Pointer()) {
        if (value.dwordCount < 2u) return {0u, 0u};
        return {value.dwords[0] | (static_cast<std::uint64_t>(value.dwords[1]) << 32u), known.pointerBytes};
    }
    if (value.dwordCount < 4u) return {0u, 0u};
    const ShaderRecompiler::ShaderBufferResource descriptor{{value.dwords[0], value.dwords[1] & ~0x40000000u, value.dwords[2], value.dwords[3]}};
    return {descriptor.Base48(), descriptor.GetSize()};
}

std::pair<std::uint64_t, std::uint64_t> KnownWriteSpan(const ShaderRecompiler::KnownBuffer& known, const ShaderRecompiler::DescriptorValue& value, std::uint64_t address, std::uint64_t bytes) {
    static const bool extents = std::getenv("APS5_RECODE_NO_WRITE_EXTENTS") == nullptr;
    if (!extents || !known.written || known.Pointer() || !known.WriteBounded() || value.dwordCount < 4u || address == 0u) return {address, bytes};
    const bool swizzled = (value.dwords[1] >> 31u) != 0u && ((value.dwords[1] >> 16u) & 0x3fffu) != 0u;
    const bool addsThread = ((value.dwords[3] >> 23u) & 1u) != 0u;
    if (swizzled || addsThread || known.writeBegin >= bytes) return {address, bytes};
    return {address + known.writeBegin, std::min<std::uint64_t>(known.writeEnd, bytes) - known.writeBegin};
}

ShaderRecompiler::SpirvTarget HeapTarget(const ShaderRecompiler::SpirvTarget& device) {
    auto target = device;
    target.directResources = true;
    return target;
}

bool DecodePrograms(const ProgramInputs& inputs, DriverDetail::DrawDecode& decode, std::string& reason) {
    const auto& queue = inputs.queue;
    decode.state = Graphics::DecodeState(queue, DriverDetail::VertexWorkgroupRequired(queue, inputs.registry));
    DriverDetail::DecodeGraphicsPrograms(decode, queue, inputs.registry, false, true);
    auto& state = decode.state;
    if (static const bool masks = std::getenv("APS5_RECODE_TRACE_CB_MASKS") != nullptr; masks) {
        static std::mutex mutex;
        static std::vector<std::array<std::uint32_t, 5>> seen;
        const std::array<std::uint32_t, 5> key{DriverDetail::readRegister(queue.context, 0x8e), DriverDetail::readRegister(queue.context, 0x8f), DriverDetail::readRegister(queue.context, 0x1c5), DriverDetail::readRegister(queue.context, 0x202), static_cast<std::uint32_t>(state.colors.size())};
        std::lock_guard lock(mutex);
        if (std::ranges::find(seen, key) == seen.end() && seen.size() < 200u) {
            seen.push_back(key);
            std::string slots;
            for (const auto& color : state.colors) {
                char text[24];
                std::snprintf(text, sizeof(text), " 0x%llx", static_cast<unsigned long long>(color.address));
                slots += text;
            }
            std::fprintf(stderr, "[recode-cb-masks] target mask %08x shader mask %08x export format %08x color control %08x -> %u colours:%s\n", key[0], key[1], key[2], key[3], key[4], slots.c_str());
        }
    }
    if (static const bool depths = std::getenv("APS5_RECODE_TRACE_DEPTH_STATE") != nullptr; depths && state.depth) {
        static std::mutex mutex;
        static std::vector<std::array<std::uint64_t, 7>> seen;
        const auto& last = decode.programs.empty() ? nullptr : decode.programs.back().snapshot;
        const auto program = last != nullptr ? Downgrades::ProgramHash(last->codeAddress + decode.programs.back().codeOffset * sizeof(std::uint32_t)) : 0u;
        const std::array<std::uint64_t, 7> key{DriverDetail::readRegister(queue.context, 0x200), DriverDetail::readRegister(queue.context, 0x010), DriverDetail::readRegister(queue.context, 0x00b), DriverDetail::readRegister(queue.context, 0x000), state.depth->address, state.colors.size(), program};
        static const auto window = [] {
            const std::string text = std::getenv("APS5_RECODE_TRACE_DEPTH_STATE");
            const auto dash = text.find('-');
            if (dash == std::string::npos) return std::pair<std::uint64_t, std::uint64_t>{0u, ~std::uint64_t{0}};
            return std::pair<std::uint64_t, std::uint64_t>{std::strtoull(text.substr(0, dash).c_str(), nullptr, 16), std::strtoull(text.substr(dash + 1).c_str(), nullptr, 16)};
        }();
        std::lock_guard lock(mutex);
        if (static std::unordered_map<std::uint32_t, std::uint64_t> lastAddress; state.depth->address >= window.first && state.depth->address < window.second && lastAddress.size() < 4096u) {
            const auto size = DriverDetail::readRegister(queue.context, 0x007);
            if (const auto last = lastAddress.find(size); last == lastAddress.end() || last->second != state.depth->address) {
                lastAddress[size] = state.depth->address;
                const auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                std::fprintf(stderr, "[recode-depth-change] at %lld us size %08x depth 0x%llx program %016llx\n", static_cast<long long>(microseconds), size, static_cast<unsigned long long>(state.depth->address), static_cast<unsigned long long>(program));
            }
        }
        if (state.depth->address >= window.first && state.depth->address < window.second && std::ranges::find(seen, key) == seen.end() && seen.size() < 4096u) {
            seen.push_back(key);
            std::fprintf(stderr, "[recode-depth-state] program %016llx depth control %08llx z info %08llx clear %08llx render control %08llx depth 0x%llx colours %llu; z read %08x write %08x stencil read %08x write %08x depth view %08x size %08x bounds %08x %08x\n", static_cast<unsigned long long>(key[6]), static_cast<unsigned long long>(key[0]), static_cast<unsigned long long>(key[1]), static_cast<unsigned long long>(key[2]), static_cast<unsigned long long>(key[3]), static_cast<unsigned long long>(key[4]), static_cast<unsigned long long>(key[5]), DriverDetail::readRegister(queue.context, 0x012), DriverDetail::readRegister(queue.context, 0x014), DriverDetail::readRegister(queue.context, 0x013), DriverDetail::readRegister(queue.context, 0x015), DriverDetail::readRegister(queue.context, 0x002), DriverDetail::readRegister(queue.context, 0x007), DriverDetail::readRegister(queue.context, 0x008), DriverDetail::readRegister(queue.context, 0x009));
        }
    }
    const bool meshOnly = state.stages.mesh && !state.stages.tessellation && !state.stages.tessellationGeometry && inputs.context.meshShader;
    static const bool recordsTessellation = std::getenv("APS5_RECODE_NO_TESSELLATION") == nullptr;
    const bool tessellationOnly = recordsTessellation && state.stages.tessellation && !state.stages.tessellationGeometry && !state.stages.mesh && inputs.context.tessellationShader;
    if (static std::atomic<std::uint32_t> lines{0}; (state.stages.mesh || state.stages.tessellation) && Downgrades::Active() && lines.fetch_add(1, std::memory_order_relaxed) < 4u) std::fprintf(stderr, "[recode-mesh] decoded: mesh %d tessellation %d with geometry %d, device mesh %d, path %d, roles %zu\n", state.stages.mesh ? 1 : 0, state.stages.tessellation ? 1 : 0, state.stages.tessellationGeometry ? 1 : 0, inputs.context.meshShader ? 1 : 0, static_cast<int>(state.stages.path), decode.roles.size());
    if (!meshOnly && !tessellationOnly && (state.stages.mesh || state.stages.tessellation || state.stages.tessellationGeometry)) {
        reason = state.stages.tessellationGeometry ? "mesh or tessellation stages: tessellation with geometry" : state.stages.tessellation ? "mesh or tessellation stages: tessellation" : "mesh or tessellation stages: mesh without device support";
        if (Downgrades::Active()) {
            static std::mutex mutex;
            static std::vector<std::uint64_t> seen;
            std::lock_guard lock(mutex);
            for (const auto& color : state.colors) {
                if (color.address == 0 || std::ranges::find(seen, color.address) != seen.end() || seen.size() >= 64u) continue;
                seen.push_back(color.address);
                std::fprintf(stderr, "[recode-refused-target] %s draw writes colour 0x%llx %ux%u format %d\n", reason.c_str(), static_cast<unsigned long long>(color.address), color.extent.width, color.extent.height, static_cast<int>(color.format));
            }
        }
        return false;
    }
    if (std::ranges::any_of(decode.roles, [](Role role) { return role == Role::GeometryBack; })) {
        reason = "geometry stage";
        return false;
    }
    if (state.sampleLocationGrid && (inputs.context.sampleLocationGridSampleCounts & state.samples) == 0u) {
        reason = "sample location grid";
        return false;
    }
    if (std::ranges::any_of(decode.programs, [](const DriverDetail::DrawProgram& program) { return program.binary.codeAddress == DriverDetail::DepthCopyPixelProgramAddress(true) || program.binary.codeAddress == DriverDetail::StencilCopyPixelProgramAddress(true); })) {
        reason = "depth or stencil copy program";
        return false;
    }
    std::span<const std::byte> fragmentHeader;
    for (const auto& program : decode.programs) {
        if (program.binary.stage != Stage::Fragment) continue;
        fragmentHeader = program.binary.header;
        break;
    }
    auto& pixel = decode.pixel;
    pixel = Graphics::DecodePixelStageInfo(queue.context, Graphics::ExportMappings(state), Graphics::PixelProgramSkipped(queue), fragmentHeader);
    Graphics::NormalizeUnusedViewportDepth(state, pixel);
    Graphics::ApplyViewportIndex(inputs.context, state);
    Graphics::ApplyDepthRemap(inputs.context, state);
    Graphics::ApplyDepthBoundsEmulation(inputs.context, state, pixel);
    Graphics::ApplyReadOnlyDepthBoundsComparison(state, pixel, readOnlyDepthBoundsCompare());
    if (static const char* listed = std::getenv("APS5_RECODE_TRACE_DRAW_STATE"); listed != nullptr && *listed != '\0') {
        for (const auto& program : decode.programs) {
            if (program.snapshot == nullptr) continue;
            const auto hash = Downgrades::ProgramHash(program.snapshot->codeAddress + program.codeOffset * sizeof(std::uint32_t));
            if (!Downgrades::ListedHash(listed, hash)) continue;
            char text[640];
            std::snprintf(text, sizeof(text), "[recode-draw-state] program %016llx viewport %.1f %.1f %.1f %.1f depth %.4f %.4f (+%zu) scissor %d %d %u %u extent %ux%u cull %u front %d topology %d discard %d depth test %d write %d compare %d clamp %d [%.3f %.3f] remap %u %.3f %.3f negative-one %d clip %08x vte %08x depth 0x%llx colours %zu", static_cast<unsigned long long>(hash), state.viewport.x, state.viewport.y, state.viewport.width, state.viewport.height, state.viewport.minDepth, state.viewport.maxDepth, state.extraViewports.size(), state.scissor.offset.x, state.scissor.offset.y, state.scissor.extent.width, state.scissor.extent.height, state.renderExtent.width, state.renderExtent.height, static_cast<unsigned>(state.cullMode), static_cast<int>(state.frontFace), static_cast<int>(state.topology), state.rasterizerDiscard ? 1 : 0, state.depthTest ? 1 : 0, state.depthWrite ? 1 : 0, static_cast<int>(state.depthCompare), static_cast<int>(state.depthClamp), state.depthClampMin, state.depthClampMax, state.depthRemap.mode, state.depthRemap.scale, state.depthRemap.offset, state.negativeOneToOne ? 1 : 0, DriverDetail::readRegister(queue.context, 0x204), DriverDetail::readRegister(queue.context, 0x206), static_cast<unsigned long long>(state.depth ? state.depth->address : 0u), state.colors.size());
            static std::mutex mutex;
            static std::vector<std::string> seen;
            std::string line(text);
            if (state.depthBias) {
                char part[128];
                std::snprintf(part, sizeof(part), "; depth bias constant %g slope %g clamp %g%s", static_cast<double>(state.depthBiasConstant), static_cast<double>(state.depthBiasSlope), static_cast<double>(state.depthBiasClamp), state.depthBiasPerFace ? " per face" : "");
                line += part;
            }
            {
                const auto reg = [&](std::uint32_t offset) {
                    const auto it = queue.context.find(offset);
                    return it == queue.context.end() ? 0xeeeeeeeeu : static_cast<unsigned>(it->second);
                };
                char part[160];
                std::snprintf(part, sizeof(part), "; raster %08x offset format %08x clamp %08x front %08x %08x back %08x %08x", reg(0x205), reg(0x2de), reg(0x2df), reg(0x2e0), reg(0x2e1), reg(0x2e2), reg(0x2e3));
                line += part;
            }
            for (const auto& blend : state.blends) {
                char part[96];
                std::snprintf(part, sizeof(part), "; blend %u colour %d %d op %d alpha %d %d op %d mask %x", blend.blendEnable, static_cast<int>(blend.srcColorBlendFactor), static_cast<int>(blend.dstColorBlendFactor), static_cast<int>(blend.colorBlendOp), static_cast<int>(blend.srcAlphaBlendFactor), static_cast<int>(blend.dstAlphaBlendFactor), static_cast<int>(blend.alphaBlendOp), static_cast<unsigned>(blend.colorWriteMask));
                line += part;
            }
            std::lock_guard lock(mutex);
            if (seen.size() < 120u && std::ranges::find(seen, line) == seen.end()) {
                seen.push_back(line);
                std::fprintf(stderr, "%s\n", line.c_str());
            }
        }
    }
    pixel.targetExportPacking = Graphics::ExportPackings(state);
    pixel.dualSourceBlend = state.dualSourceBlend;
    pixel.reversedBlend = state.reversedBlend;
    pixel.targetMerges = Graphics::ExportTargetMerges(state);
    pixel.alphaToCoverage = state.alphaToCoverage;
    pixel.quadPixelMask = Graphics::QuadPixelMask(state);
    pixel.quadSampleMask = Graphics::QuadSampleMasks(state, pixel.sampleOrder);
    if (pixel.stencilRefExportEnable && Graphics::StencilReferenceUnused(state)) {
        const auto& capabilities = inputs.target.supportedCapabilities;
        if (std::ranges::find(capabilities, static_cast<std::uint32_t>(spv::CapabilityStencilExportEXT)) == capabilities.end()) pixel.stencilRefExportEnable = false;
    }
    if (pixel.ancillary) pixel.rasterPrimitive = Graphics::RasterPrimitiveOf(state);
    if (pixel.ancillary) pixel.layerExported = state.layerExports != 0;
    pixel.ditheredAlphaToCoverage = state.ditheredAlphaToCoverage;
    pixel.ditheredAlphaSamples = state.ditheredAlphaSamples;
    pixel.iteratesSamples = state.perSampleShading;
    pixel.sampleLocations = Graphics::PixelSampleLocations(state, pixel);
    return true;
}

void shareSupplies() {
    static const bool shared = [] {
        const bool on = std::getenv("APS5_RECODE_COPY_SUPPLIED_WORDS") == nullptr;
        ShaderMemory::SetSharedSupplies(on);
        return on;
    }();
    static_cast<void>(shared);
}

bool BuildPrograms(const ProgramInputs& inputs, const DrawFacts& facts, ProgramSet& out, std::string& reason) try {
    shareSupplies();
    out.stages.clear();
    out.memory.clear();
    out.decodeReads.clear();
    out.nanoseconds = {};
    auto mark = std::chrono::steady_clock::now();
    const auto lap = [&](ProgramPhase phase) {
        const auto now = std::chrono::steady_clock::now();
        out.nanoseconds[phase] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - mark).count());
        mark = now;
    };
    const bool decoded = DecodePrograms(inputs, out.decode, reason);
    lap(PhaseDecode);
    if (!decoded) return false;
    if (out.decode.state.stages.mesh) {
        if (static std::atomic<std::uint32_t> lines{0}; Downgrades::Active() && lines.fetch_add(1, std::memory_order_relaxed) < 4u) std::fprintf(stderr, "[recode-mesh] program set decoded: %zu programs, first user sgpr %u, %zu user words, indices %u size %u indexed %d indirect %d\n", out.decode.programs.size(), out.decode.programs.front().firstUserSgpr, out.decode.programs.front().userData.size(), facts.indexCount, facts.indexSize, facts.indexed ? 1 : 0, facts.indirect ? 1 : 0);
        auto& words = out.decode.programs.front().userData;
        if (out.decode.programs.front().firstUserSgpr != 0u || words.size() < ShaderRecompiler::MeshIndexBufferUserWord + 4u) {
            reason = "mesh program lacks the hidden user words";
            return false;
        }
        const Pm4::DrawParameters parameters{facts.indexAddress, facts.indirect ? std::max(facts.indexCount, 1u) : facts.indexCount, facts.indexSize, facts.indirect ? 1u : facts.instanceCount, 0u, facts.indexed};
        const auto descriptor = Graphics::MeshIndexBufferDescriptor(parameters);
        std::copy(descriptor.begin(), descriptor.end(), words.begin() + ShaderRecompiler::MeshIndexBufferUserWord);
    }
    const auto& decode = out.decode;
    const auto& programs = decode.programs;
    const auto& state = decode.state;
    auto& memory = out.memory;
    memory.reserve(2 * programs.size() + 32);
    DriverDetail::AppendProgramMemory(memory, programs);
    const auto initialMemory = memory.size();
    std::vector<ShaderRecompiler::LinkedProgram> linked;
    linked.reserve(programs.size());
    for (std::size_t i = 0; i < programs.size(); ++i) linked.push_back({decode.roles[i], programs[i].binary, programs[i].userDataBase, programs[i].firstUserSgpr, programs[i].userData});
    std::vector<std::optional<ShaderRecompiler::ShaderVertexStageInfo>> vertexInfos(programs.size());
    std::vector<Graphics::DecodeRead> reads;
    for (std::size_t i = 0; i < programs.size(); ++i) {
        const auto& program = programs[i];
        if (program.binary.stage == Stage::Fragment) continue;
        reads.clear();
        auto info = DriverDetail::DecodeOrderedVertexStageInfo(program.binary.header, program.binary.headerAddress, program.userData, reads, 8u - program.firstUserSgpr);
        for (const auto& read : reads) {
            if (read.address != 0u && read.size != 0u) out.decodeReads.emplace_back(read.address, static_cast<std::uint64_t>(read.size));
        }
        info.paClVsOutCntl = DriverDetail::PositionExportLayout(program.snapshot.get(), program.codeOffset, program.binary.code, DriverDetail::readRegister(inputs.queue.context, 0x207), program.tailContinuation.get()) | state.layerExports | state.viewportExports;
        info.depthRemapMode = state.depthRemap.mode;
        Graphics::ApplyPointSize(state, info);
        vertexInfos[i] = info;
    }
    ShaderMemory shaderMemory(memory, &capturePendingSpan, nullptr, nullptr, &capturePendingSpan);
    const bool hasFragment = std::ranges::any_of(programs, [](const DriverDetail::DrawProgram& program) { return program.binary.stage == Stage::Fragment; });
    std::uint32_t pushCursor = 0;
    for (std::size_t i = 0; i < programs.size(); ++i) {
        const auto& program = programs[i];
        const auto stage = program.binary.stage;
        if (program.snapshot == nullptr) {
            reason = "program without a snapshot";
            return false;
        }
        pushCursor = Graphics::StagePushOffset(pushCursor, stage, inputs.fixedSlots);
        if (pushCursor > Graphics::PushBlockBytes(inputs.fixedSlots)) {
            reason = "push offset past the push block";
            return false;
        }
        const auto budget = Graphics::StagePushBudget(Graphics::StagePushLimit(state.stages, pushCursor, state.depthRemap.mode != 0u), pushCursor, stage, inputs.fixedSlots, hasFragment);
        ShaderRecompiler::RecompileRequest request{
            program.binary,
            {Graphics::StageWaveSize(state.stages, stage), program.firstUserSgpr, program.userData, std::nullopt, stage == Stage::Fragment ? std::optional(decode.pixel) : std::nullopt, vertexInfos[i], memory, DriverDetail::RegisteredFloatMode(*program.snapshot)},
            inputs.target,
            {0, 0, pushCursor, budget},
            ShaderRecompiler::GraphicsCompileContext{program.firstUserSgpr, linked, Graphics::StageMeshConfiguration(state.stages, stage), state.stages.tessellation, {facts.indexAddress, facts.indexCount, facts.indexSize, facts.instanceCount}, std::nullopt},
        };
        lap(PhaseDecode);
        StageProgram built;
        if (!materializeStage(inputs, request, *program.snapshot, program.codeOffset, budget, shaderMemory, out, lap, built, reason)) return false;
        const auto& result = built.result;
        std::vector<ShaderRecompiler::VertexAttribute> attributes = result->vertexAttributes;
        for (auto& attribute : attributes) {
            const auto& live = vertexInfos[i];
            if (!live.has_value() || attribute.location >= live->resources.size()) {
                reason = "vertex attribute without live vertex info";
                return false;
            }
            const auto& fields = live->resources[attribute.location].fields;
            if (fields[3] != attribute.resource.fields[3] || (fields[1] >> 16u) != (attribute.resource.fields[1] >> 16u)) {
                reason = "vertex format differs from the template";
                return false;
            }
            attribute.resource = live->resources[attribute.location];
        }
        built.stage = stage;
        built.codeAddress = program.binary.codeAddress;
        built.pushOffset = result->pushConstants.empty() ? 0u : pushCursor;
        built.vertexAttributes = std::move(attributes);
        built.vertexKey = vertexInfos[i].has_value() ? VertexFormatHash(*vertexInfos[i]) : 0u;
        FormGpuKeys(built, request.context.userData);
        out.stages.push_back(std::move(built));
        pushCursor += static_cast<std::uint32_t>(out.stages.back().result->pushConstants.size());
    }
    captureBorderColors(inputs.queue, out);
    appendMaterializedReads(out.memory, initialMemory, out.decodeReads);
    if (static std::atomic<std::uint32_t> lines{0}; state.stages.mesh && Downgrades::Active() && lines.fetch_add(1, std::memory_order_relaxed) < 4u) std::fprintf(stderr, "[recode-mesh] program set built: mesh %016llx\n", static_cast<unsigned long long>(Downgrades::ProgramHash(out.stages.front().codeAddress)));
    return true;
} catch (const std::exception& error) {
    reason = error.what();
    return false;
}

bool BuildComputeProgram(const ProgramInputs& inputs, const DispatchFacts& facts, ProgramSet& out, std::string& reason) try {
    shareSupplies();
    out.stages.clear();
    out.memory.clear();
    out.decodeReads.clear();
    out.nanoseconds = {};
    auto mark = std::chrono::steady_clock::now();
    const auto lap = [&](ProgramPhase phase) {
        const auto now = std::chrono::steady_clock::now();
        out.nanoseconds[phase] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - mark).count());
        mark = now;
    };
    const auto& shader = inputs.queue.shader;
    const auto address = (static_cast<std::uint64_t>(DriverDetail::readRegister(shader, 0x20c)) << 8u) | (static_cast<std::uint64_t>(DriverDetail::readRegister(shader, 0x20d) & 0xffu) << 40u);
    if (DriverDetail::SkippedShader(address) || DriverDetail::RefusedDispatch(address)) {
        reason = "skipped or refused compute program";
        return false;
    }
    auto snapshot = DriverDetail::RegisteredProgram(inputs.registry, address, {0});
    if (snapshot == nullptr) snapshot = DriverDetail::ReadRawShader(address);
    if (snapshot == nullptr || snapshot->type != 0) {
        reason = "compute program without a compute shader";
        return false;
    }
    const auto userCount = (DriverDetail::readRegister(shader, 0x213) >> 1u) & 0x1fu;
    std::vector<std::uint32_t> userData;
    userData.reserve(userCount);
    for (std::uint32_t index = 0; index < userCount; ++index) userData.push_back(DriverDetail::readUserData(shader, 0x240 + index));
    auto compute = Graphics::DecodeComputeStageInfo(shader, snapshot->header);
    const auto codeOffset = static_cast<std::size_t>((address - snapshot->codeAddress) / sizeof(std::uint32_t));
    out.computeSnapshot = snapshot;
    out.compute = compute;
    ApplyPartialThreads(compute, facts, shader);
    if (facts.indirect && (facts.initiator & 0x20u) != 0u) {
        reason = "indirect dispatch in thread units";
        return false;
    }
    std::vector<ShaderRecompiler::MemoryRegion>& memory = out.memory;
    memory.push_back({snapshot->codeAddress, std::as_bytes(std::span(snapshot->code))});
    if (!snapshot->header.empty()) memory.push_back({snapshot->headerAddress, snapshot->header});
    const auto initialMemory = memory.size();
    const auto waveSize = (facts.initiator & 0x8000u) != 0u ? 32u : 64u;
    const auto* target = waveSize == 32u ? inputs.computeWave32 : inputs.computeWave64;
    if (target == nullptr) {
        reason = "no compute target";
        return false;
    }
    constexpr std::uint32_t budget = 128u;
    ShaderRecompiler::RecompileRequest request{
        {Stage::Compute, address, std::span(snapshot->code).subspan(codeOffset), snapshot->headerAddress, snapshot->header},
        {waveSize, 0, userData, compute, std::nullopt, std::nullopt, memory, DriverDetail::DispatchFloatMode(*snapshot, shader)},
        *target,
        {0, 0, 0, budget},
    };
    lap(PhaseDecode);
    ShaderMemory shaderMemory(memory, &capturePendingSpan, nullptr, nullptr, &capturePendingSpan);
    StageProgram built;
    if (!materializeStage(inputs, request, *snapshot, codeOffset, budget, shaderMemory, out, lap, built, reason)) return false;
    built.stage = Stage::Compute;
    built.codeAddress = address;
    built.pushOffset = 0u;
    FormGpuKeys(built, request.context.userData);
    out.stages.push_back(std::move(built));
    captureBorderColors(inputs.queue, out);
    appendMaterializedReads(out.memory, initialMemory, out.decodeReads);
    return true;
} catch (const std::exception& error) {
    reason = error.what();
    return false;
}


std::string ProgramSetDifference(const ProgramSet& left, const ProgramSet& right) {
    if (left.stages.size() != right.stages.size()) return "stage count";
    std::string out;
    const auto add = [&](std::size_t stage, const char* what) {
        out += "stage ";
        out += std::to_string(stage);
        out += ' ';
        out += what;
        out += "; ";
    };
    for (std::size_t index = 0; index < left.stages.size(); ++index) {
        const auto& a = left.stages[index];
        const auto& b = right.stages[index];
        if (a.codeAddress != b.codeAddress) {
            add(index, "code");
            continue;
        }
        if ((a.capture == nullptr) != (b.capture == nullptr)) {
            add(index, "capture presence");
        } else if (a.capture != nullptr && a.capture != b.capture) {
            const auto partsA = missParts(a.capture->snapshot);
            const auto partsB = missParts(b.capture->snapshot);
            for (std::size_t part = 0; part < partsA.size(); ++part) {
                if (partsA[part] != partsB[part]) add(index, MissPartNames[part]);
            }
            if (a.capture->snapshot.userData != b.capture->snapshot.userData) add(index, "captured user data");
        }
        if (a.words.pushConstants != b.words.pushConstants) add(index, "push constants");
        if (a.words.bindings.size() != b.words.bindings.size()) {
            add(index, "binding count");
        } else {
            for (std::size_t binding = 0; binding < a.words.bindings.size(); ++binding) {
                const auto& [positionA, wordsA] = a.words.bindings[binding];
                const auto& [positionB, wordsB] = b.words.bindings[binding];
                if (positionA != positionB || wordsA.size() != wordsB.size()) {
                    add(index, "binding shape");
                    break;
                }
                for (std::size_t word = 0; word < wordsA.size(); ++word) {
                    if (wordsA[word] == wordsB[word]) continue;
                    char text[96];
                    std::snprintf(text, sizeof(text), "binding %u word %zu 0x%08x/0x%08x", positionA, word, wordsA[word], wordsB[word]);
                    add(index, text);
                    break;
                }
            }
        }
        if (a.result != nullptr && b.result != nullptr && a.result != b.result && !(a.result->spirv.ContentHash() == b.result->spirv.ContentHash())) add(index, "module");
    }
    if (left.decodeReads != right.decodeReads) {
        std::size_t first = 0;
        while (first < left.decodeReads.size() && first < right.decodeReads.size() && left.decodeReads[first] == right.decodeReads[first]) ++first;
        char text[224];
        const auto at = [](const std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads, std::size_t index) { return index < reads.size() ? reads[index] : std::pair<std::uint64_t, std::uint64_t>{0u, 0u}; };
        const auto a = at(left.decodeReads, first);
        const auto b = at(right.decodeReads, first);
        std::snprintf(text, sizeof(text), "decode reads %zu/%zu, first differing #%zu 0x%llx+0x%llx/0x%llx+0x%llx; ", left.decodeReads.size(), right.decodeReads.size(), first, static_cast<unsigned long long>(a.first), static_cast<unsigned long long>(a.second), static_cast<unsigned long long>(b.first), static_cast<unsigned long long>(b.second));
        out += text;
    }
    return out;
}

void TakeReadList(const ReadLists::ReadList& list, const ReadLists::RunState& state, StageProgram& stage, std::vector<std::pair<std::uint64_t, std::uint64_t>>& decodeReads) {
    takeReadList(list, state, stage, decodeReads);
}

void FormGpuKeys(StageProgram& stage, std::span<const std::uint32_t> userData) {
    stage.gpuKeys.reset();
    if (!GpuImages::Current().keys || GpuImages::Installed() == nullptr) return;
    if (stage.capture == nullptr || stage.capture->plan == nullptr || stage.variant == nullptr || !stage.capture->snapshot.tables.tables.empty() || !GpuImages::Served(stage.result.get(), stage.variant->info)) return;
    stage.gpuKeys = GpuImages::StageKeys(*stage.capture->plan, stage.variant->info, stage.capture->snapshot, userData, stage.codeAddress);
}

std::uint64_t VertexFormatHash(const ShaderRecompiler::ShaderVertexStageInfo& vertex) {
    std::uint64_t vertexHash = 14695981039346656037ull;
    const auto mix = [&](std::uint64_t value) {
        vertexHash ^= value;
        vertexHash *= 1099511628211ull;
    };
    mix(vertex.resources.size());
    for (const auto& resource : vertex.resources) {
        mix(resource.fields[3]);
        mix(resource.fields[1] >> 16u);
    }
    return vertexHash;
}

void ApplyPartialThreads(ShaderRecompiler::ShaderComputeStageInfo& compute, const DispatchFacts& facts, const Registers& shader) {
    const std::array<std::uint32_t, 3> groups{facts.groupsX, facts.groupsY, facts.groupsZ};
    if (!facts.indirect && (facts.initiator & 0x20u) != 0u) {
        for (std::uint32_t axis = 0; axis < 3; ++axis) {
            if (groups[axis] % compute.numThreads[axis] != 0u) compute.partialThreads = groups;
        }
    }
    if (!facts.indirect && (facts.initiator & 0x2u) != 0u) {
        const auto partial = Pm4::PartialGroupThreads(groups, {DriverDetail::readRegister(shader, 0x207), DriverDetail::readRegister(shader, 0x208), DriverDetail::readRegister(shader, 0x209)});
        if (partial != std::array<std::uint32_t, 3>{}) compute.partialThreads = partial;
    }
}

void NoteLaneFlip() {
    laneFlips().fetch_add(1, std::memory_order_relaxed);
}

}
