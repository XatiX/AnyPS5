#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/Heap.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "IntermediateRepresentation/IrProgram.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include "Optimization/SrtWalker.hpp"
#include "ImageTableAbi.hpp"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string_view>
#include <utility>

namespace AgcDriver::Unified::GpuImages {

namespace {

namespace Abi = ShaderRecompiler::DeviceImageTableAbi;
namespace Bindless = ShaderRecompiler::BindlessImageAbi;
using Materializer = ShaderRecompiler::ResourceMaterializer;

constexpr VkBufferUsageFlags DeviceUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
constexpr VkMemoryPropertyFlags MappedProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
constexpr std::size_t UpdateBufferBytes = 65536u;
constexpr std::uint32_t MinSeenSlots = 4096u;
constexpr std::uint64_t GuestPageBytes = 4096u;
constexpr std::uint32_t ReductionBits = 3u << 29u;
constexpr std::uint64_t DomainPositions = 256u;

constexpr std::uint64_t AddressMask = 0xffffffffffffull;
constexpr std::uint32_t MetadataWord = 6u;
constexpr std::uint32_t MetadataLowShift = 24u;

std::uint32_t causeBit(PassCause cause) {
    return 1u << static_cast<std::uint32_t>(cause);
}

struct FormTally {
    std::atomic<std::uint64_t> sets{0};
    std::atomic<std::uint64_t> memoHits{0};
    std::atomic<std::uint64_t> tables{0};
    std::atomic<std::uint64_t> keys{0};
    std::array<std::atomic<std::uint64_t>, TableSkips> skipped{};
};

FormTally& formTally() {
    static FormTally tally;
    return tally;
}

std::atomic<std::uint64_t>& nextSetId() {
    static std::atomic<std::uint64_t> id{1};
    return id;
}

struct ColumnRef {
    const ShaderRecompiler::TableColumn* column = nullptr;
    std::array<std::uint32_t, 4> heap{};
    std::vector<Use> uses;
    bool narrowed = false;
    std::vector<std::uint32_t> domain;
};

struct WalkerRead {
    TableSource source;
    TableRead status = TableRead::Ok;
};

bool walkerRead(void* context, std::uint64_t address, std::uint32_t* value) {
    auto& read = *static_cast<WalkerRead*>(context);
    const auto status = read.source.read(read.source.context, address, value, 1u);
    if (status == TableRead::Ok) return true;
    if (read.status != TableRead::GpuWritten) read.status = status;
    return false;
}

void noteSkip(FormNotes& notes, TableSkip reason) {
    ++notes.skipped[static_cast<std::size_t>(reason)];
}

bool simpleColumn(const ShaderRecompiler::IrResourcePlan& plan, const ShaderRecompiler::TableColumn& column) {
    if (column.indirect || column.selected || column.dynamic || column.buffer || column.sampler || !column.pointerHops.empty()) return false;
    if (column.dwordCount == 0u || column.dwordCount > Abi::DescriptorWords || column.stride == 0u) return false;
    const auto known = [&](std::uint32_t source) { return source < plan.descriptorSources.size() && !plan.descriptorSources[source].tableColumn.has_value(); };
    return known(column.heapSource) && std::ranges::all_of(column.keyDomains, [&](const ShaderRecompiler::KeyDomain& domain) { return known(domain.source); });
}

void narrowDomain(const ShaderRecompiler::IrResourcePlan& plan, const ShaderRecompiler::TableColumn& column, ShaderRecompiler::SrtRuntime& runtime, const TableSource& source, ColumnRef& ref) {
    std::vector<std::uint32_t> values{0u};
    for (const auto& domain : column.keyDomains) {
        ShaderRecompiler::DescriptorValue key;
        try {
            ShaderRecompiler::SrtWalker{}.EvaluateDescriptorSource(plan, domain.source, runtime, key);
        } catch (const std::exception&) {
            return;
        }
        if (domain.value) {
            values.push_back(key.dwords[0]);
            continue;
        }
        if ((key.dwords[3] >> 30u) != 0u || domain.stride == 0u) return;
        const auto base = ((static_cast<std::uint64_t>(key.dwords[1]) << 32u) | key.dwords[0]) & 0xffffffffffffull;
        const auto stride = (key.dwords[1] >> 16u) & 0x3fffu;
        const std::uint64_t size = stride == 0u ? key.dwords[2] : static_cast<std::uint64_t>(stride) * key.dwords[2];
        const std::uint64_t first = domain.offset & ~3u;
        const std::uint64_t positions = size >= first + 4u ? (size - first - 4u) / domain.stride + 1u : 0u;
        if (positions > DomainPositions) return;
        for (std::uint64_t index = 0; index < positions; ++index) {
            std::uint32_t word = 0;
            if (source.read(source.context, base + first + index * domain.stride, &word, 1u) != TableRead::Ok) return;
            values.push_back(word);
        }
    }
    ref.narrowed = true;
    ref.domain = std::move(values);
}

std::vector<ColumnRef> columnsOf(const ShaderRecompiler::IrResourcePlan& plan, const ShaderRecompiler::CompiledShaderInfo& compiled, const ShaderRecompiler::ResourceSnapshot& snapshot, std::span<const std::uint32_t> userData, std::uint64_t shaderBase, const TableSource& source, FormNotes& notes) {
    std::vector<ColumnRef> columns;
    const auto& info = compiled.info;
    for (std::uint32_t resource = 0; resource < info.images.size(); ++resource) {
        if (!Materializer::BindlessImage(info, compiled.stage, resource)) continue;
        const auto& image = info.images[resource];
        const auto sourceIndex = resource < plan.info.images.size() ? plan.info.images[resource].source : image.source;
        if (sourceIndex >= plan.descriptorSources.size() || !plan.descriptorSources[sourceIndex].tableColumn.has_value() || !simpleColumn(plan, *plan.descriptorSources[sourceIndex].tableColumn)) {
            noteSkip(notes, TableSkip::Shape);
            continue;
        }
        const auto& column = *plan.descriptorSources[sourceIndex].tableColumn;
        const auto id = Materializer::BindlessInterfaceId(image, info.runtimeImageModes[resource]);
        std::vector<Use> uses;
        bool tableSampler = false;
        for (const auto& pair : info.sampledPairs) {
            if (pair.image != resource || pair.sampler >= info.samplers.size()) continue;
            if (info.samplers[pair.sampler].table != ShaderRecompiler::NoTable) {
                tableSampler = true;
                continue;
            }
            Use use{id, Bindless::DirectSamplerClass, {}};
            if (pair.sampler < snapshot.samplers.size()) std::copy_n(snapshot.samplers[pair.sampler].dwords.begin(), use.sampler.size(), use.sampler.begin());
            use.sampler[0] = DirectSamplerWord0(use.sampler[0]);
            uses.push_back(use);
        }
        if (!image.sampledOnly) uses.push_back({id, Bindless::NoSamplerClass, {}});
        if (tableSampler) noteSkip(notes, TableSkip::TableSampler);
        if (uses.empty()) continue;
        if (const auto known = std::ranges::find_if(columns, [&](const ColumnRef& ref) { return ref.column == &column; }); known != columns.end()) {
            known->uses.insert(known->uses.end(), uses.begin(), uses.end());
            continue;
        }
        ShaderRecompiler::DescriptorValue value;
        WalkerRead read{source};
        ShaderRecompiler::SrtRuntime runtime;
        runtime.userData = userData;
        runtime.shaderBase = shaderBase;
        runtime.readMemory = &walkerRead;
        runtime.readSpecializationMemory = &walkerRead;
        runtime.userContext = &read;
        try {
            ShaderRecompiler::SrtWalker{}.EvaluateDescriptorSource(plan, column.heapSource, runtime, value);
        } catch (const std::exception&) {
            noteSkip(notes, read.status == TableRead::GpuWritten ? TableSkip::GpuWritten : TableSkip::Unreadable);
            continue;
        }
        ColumnRef ref{&column, {}, std::move(uses)};
        std::copy_n(value.dwords.begin(), ref.heap.size(), ref.heap.begin());
        if (!column.keyDomains.empty()) narrowDomain(plan, column, runtime, source, ref);
        columns.push_back(std::move(ref));
    }
    for (auto& ref : columns) {
        std::ranges::sort(ref.uses);
        ref.uses.erase(std::unique(ref.uses.begin(), ref.uses.end()), ref.uses.end());
    }
    return columns;
}

struct RecordPlace {
    std::uint64_t address = 0;
    std::uint32_t count = 0;
};

std::optional<RecordPlace> placeRecord(const ShaderRecompiler::TableColumn& column, std::uint64_t base, std::uint64_t size, std::uint32_t record) {
    const auto offset = column.addend + record * column.stride;
    if (offset >= column.foldedAddend && offset > 0xffffffffu - column.foldedCarry) return std::nullopt;
    if (column.address) {
        const auto address = ShaderRecompiler::ImageTableAbi::ScalarAddressDword(base, offset, column.offset);
        if (!address.has_value()) return std::nullopt;
        return RecordPlace{*address & ~std::uint64_t{3u}, column.dwordCount};
    }
    const std::uint64_t start = static_cast<std::uint64_t>(offset) + column.offset;
    const std::uint64_t aligned = start & ~std::uint64_t{3u};
    const std::uint64_t carried = start <= 0xffffffffull ? ((0xffffffffull - start) >> 2u) + 1u : 0u;
    const std::uint64_t sized = size >= aligned + 4u ? ((size - aligned - 4u) >> 2u) + 1u : 0u;
    const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>({carried, sized, column.dwordCount}));
    return RecordPlace{base + aligned, count};
}

void readColumn(const ColumnRef& ref, const TableSource& source, FormNotes& notes, std::vector<StreamKey>& out) {
    namespace Table = ShaderRecompiler::ImageTableAbi;
    const auto& column = *ref.column;
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    std::uint32_t records = 0;
    if (column.address) {
        base = (static_cast<std::uint64_t>(ref.heap[1]) << 32u) | ref.heap[0];
        records = Table::ScalarAddressRecords(column.stride);
    } else {
        if ((ref.heap[3] >> 30u) != 0u) return;
        base = ((static_cast<std::uint64_t>(ref.heap[1]) << 32u) | ref.heap[0]) & 0xffffffffffffull;
        const auto stride = (ref.heap[1] >> 16u) & 0x3fffu;
        size = stride == 0u ? ref.heap[2] : static_cast<std::uint64_t>(stride) * ref.heap[2];
        records = Table::ScalarBufferRecords(column.addend, column.stride, column.offset, size);
    }
    constexpr std::uint32_t MaxStreamTableRecords = 256u;
    constexpr std::uint32_t MaxStreamTableKeys = 512u;
    records = std::min(records, Table::KeyRecords(column.maxKey, column.stride));
    std::vector<std::uint32_t> chosen;
    if (ref.narrowed) {
        records = std::min(records, Table::MaxKeys);
        const std::uint32_t unwrapped = 0xffffffffu / column.stride;
        for (const auto value : ref.domain) {
            const std::uint32_t relative = value * column.stride;
            const auto record = value <= unwrapped ? value : relative % column.stride == 0u ? relative / column.stride : records;
            if (record < records) chosen.push_back(record);
        }
        std::ranges::sort(chosen);
        chosen.erase(std::unique(chosen.begin(), chosen.end()), chosen.end());
        if (chosen.size() > MaxStreamTableRecords || static_cast<std::uint64_t>(chosen.size()) * ref.uses.size() > MaxStreamTableKeys) {
            noteSkip(notes, TableSkip::TooLarge);
            return;
        }
    } else {
        if (records > MaxStreamTableRecords || static_cast<std::uint64_t>(records) * ref.uses.size() > MaxStreamTableKeys) {
            noteSkip(notes, TableSkip::TooLarge);
            return;
        }
        chosen.resize(records);
        std::iota(chosen.begin(), chosen.end(), 0u);
    }
    if (chosen.empty()) return;
    std::vector<RecordPlace> places(chosen.size());
    std::uint64_t low = ~std::uint64_t{0};
    std::uint64_t high = 0;
    for (std::size_t at = 0; at < chosen.size(); ++at) {
        const auto place = placeRecord(column, base, size, chosen[at]);
        if (!place.has_value() || place->count == 0u) continue;
        places[at] = *place;
        low = std::min(low, place->address);
        high = std::max(high, place->address + place->count * sizeof(std::uint32_t));
    }
    if (low >= high) return;
    std::vector<std::uint32_t> words(static_cast<std::size_t>((high - low) / sizeof(std::uint32_t)));
    const auto whole = source.read(source.context, low, words.data(), words.size());
    if (whole == TableRead::GpuWritten) {
        noteSkip(notes, TableSkip::GpuWritten);
        return;
    }
    ++notes.tables;
    notes.ranges.emplace_back(low, high - low);
    for (const auto& place : places) {
        if (place.count == 0u) continue;
        std::array<std::uint32_t, Abi::DescriptorWords> descriptor{};
        const auto at = static_cast<std::size_t>((place.address - low) / sizeof(std::uint32_t));
        if (whole == TableRead::Ok) {
            std::copy_n(words.begin() + static_cast<std::ptrdiff_t>(at), place.count, descriptor.begin());
        } else if (const auto status = source.read(source.context, place.address, descriptor.data(), place.count); status != TableRead::Ok) {
            if (status == TableRead::GpuWritten) {
                noteSkip(notes, TableSkip::GpuWritten);
                return;
            }
            continue;
        }
        const bool unbound = std::ranges::all_of(descriptor, [](std::uint32_t word) { return word == 0xffffffffu; });
        if (unbound || Abi::NullDescriptor(descriptor[0], descriptor[1])) continue;
        for (const auto& use : ref.uses) out.push_back({Bindless::MakeKey(std::span<const std::uint32_t, Abi::DescriptorWords>(descriptor.data(), Abi::DescriptorWords), use.interfaceId, use.samplerClass, std::span<const std::uint32_t, Abi::SamplerWords>(use.sampler.data(), Abi::SamplerWords)), 0u});
    }
}

std::shared_ptr<const KeySet> keysOf(std::span<const ColumnRef> columns, const TableSource& source, FormNotes& notes) {
    auto set = std::make_shared<KeySet>();
    for (const auto& ref : columns) readColumn(ref, source, notes, set->keys);
    std::ranges::sort(set->keys, [](const StreamKey& left, const StreamKey& right) { return left.key < right.key; });
    set->keys.erase(std::unique(set->keys.begin(), set->keys.end(), [](const StreamKey& left, const StreamKey& right) { return left.key == right.key; }), set->keys.end());
    for (auto& streamKey : set->keys) streamKey.hash = Abi::Hash(streamKey.key);
    set->id = nextSetId().fetch_add(1u, std::memory_order_relaxed);
    return set;
}

TableRead guestRead(void*, std::uint64_t address, std::uint32_t* words, std::size_t count) {
    if (count == 0u) return TableRead::Ok;
    auto& core = MemoryCore::Get();
    const auto bytes = static_cast<std::uint64_t>(count) * sizeof(std::uint32_t);
    const auto end = address + bytes;
    if (end < address) return TableRead::Unreadable;
    if (const auto cover = TableUpdates::Read(address, bytes, std::as_writable_bytes(std::span(words, count))); cover != TableUpdates::Cover::None) return cover == TableUpdates::Cover::All ? TableRead::Ok : TableRead::GpuWritten;
    for (auto page = address & ~(GuestPageBytes - 1u); page < end; page += GuestPageBytes) {
        const auto state = core.Pages().StateOf(std::max(page, address));
        if (state == PageState::GpuOwned) return TableRead::GpuWritten;
        if (state == PageState::Reserved) return TableRead::Unreadable;
        const auto first = std::max(page, address);
        const auto last = std::min(page + GuestPageBytes, end);
        if (state == PageState::Untracked && !GuestMemory::Accessible(reinterpret_cast<const void*>(first), static_cast<std::size_t>(last - first))) return TableRead::Unreadable;
    }
    if (const auto& written = core.Written(); !written.Empty() && written.Any(address, bytes)) return TableRead::GpuWritten;
    GuestMemory::CopyGuestBytes(words, reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes));
    return TableRead::Ok;
}

struct KeyMemo {
    std::vector<std::uint64_t> signature;
    std::shared_ptr<const KeySet> set;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    std::uint64_t serial = 0;
};

struct MemoTable {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, KeyMemo> entries;
};

MemoTable& keyMemos() {
    static auto* memos = new MemoTable();
    return *memos;
}

bool memoCurrent(const KeyMemo& memo, std::uint64_t serial) {
    auto& core = MemoryCore::Get();
    if (memo.serial == 0u) return false;
    const auto& written = core.Written();
    const auto& events = Events::Shared();
    for (const auto& [address, bytes] : memo.ranges) {
        if (!written.Empty() && written.Any(address, bytes)) return false;
        if (memo.serial != serial && events.ChangedSince(address, bytes, memo.serial)) return false;
        if (!core.Pages().QuietIn(address, bytes)) return false;
    }
    return true;
}

std::size_t ringWords(std::uint32_t capacity) {
    return Abi::RingRecordsWord + static_cast<std::size_t>(capacity) * Abi::RecordWords;
}

std::atomic<DeviceTable*>& installed() {
    static std::atomic<DeviceTable*> table{nullptr};
    return table;
}

}

struct DeviceTable::Rings {
    std::mutex mutex;
    std::uint32_t capacity = 0;
    std::vector<std::shared_ptr<Graphics::Buffer>> free;
    std::vector<Graphics::DeviceImageMiss> misses;
    std::uint64_t drained = 0;
    std::uint64_t written = 0;
    std::uint64_t dropped = 0;
    bool clearSeen = false;
    std::vector<std::uint32_t> used;
    std::uint64_t usedLayout = 0;
    bool usedReady = false;
    std::atomic<bool> pending{false};
};

std::uint64_t KeyAddress(const Key& key) {
    return ((static_cast<std::uint64_t>(key[1] & 0xffu) << 32u) | key[0]) << 8u;
}

static Key movedKey(const Key& key, std::uint64_t from, std::uint64_t to) {
    auto moved = key;
    const auto base = to >> 8u;
    moved[0] = static_cast<std::uint32_t>(base);
    moved[1] = (key[1] & ~0xffu) | static_cast<std::uint32_t>(base >> 32u);
    const auto metadata = (static_cast<std::uint64_t>(key[MetadataWord + 1u]) << 16u) | ((key[MetadataWord] >> MetadataLowShift) << 8u);
    if (metadata == 0u) return moved;
    const auto shifted = (metadata + to - from) & AddressMask;
    moved[MetadataWord] = (key[MetadataWord] & ((1u << MetadataLowShift) - 1u)) | (static_cast<std::uint32_t>((shifted >> 8u) & 0xffu) << MetadataLowShift);
    moved[MetadataWord + 1u] = static_cast<std::uint32_t>(shifted >> 16u);
    return moved;
}

Key KeyAt(const Key& key, std::uint64_t address) {
    const auto from = KeyAddress(key);
    return movedKey(key, from, (address & AddressMask & ~std::uint64_t{0xffffu}) | (from & 0xffffu));
}

Key KeyMovedTo(const Key& key, std::uint64_t address) {
    return movedKey(key, KeyAddress(key), address & AddressMask & ~std::uint64_t{0xffu});
}

Settings ParseSettings(const char* enabled, const char* stages, const char* programs, const char* keys) {
    Settings settings;
    settings.enabled = enabled == nullptr || *enabled == '\0' || std::string_view(enabled) != "0";
    settings.graphics = stages != nullptr && std::string_view(stages) == "all";
    settings.keys = settings.enabled && (keys == nullptr || std::string_view(keys) != "0");
    if (programs != nullptr) settings.programs = programs;
    return settings;
}

const Settings& Current() {
    static const Settings settings = ParseSettings(std::getenv("APS5_RECODE_GPU_IMAGE_TABLE"), std::getenv("APS5_RECODE_GPU_IMAGE_TABLE_STAGES"), std::getenv("APS5_RECODE_GPU_IMAGE_TABLE_PROGRAMS"), std::getenv("APS5_RECODE_GPU_IMAGE_KEYS"));
    return settings;
}

bool PrepareOnceEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_GPU_IMAGE_PREPARE_ONCE");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

constexpr VkPipelineStageFlags TableShaderStages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;

bool Lowers(const Settings& settings, ShaderRecompiler::ShaderStage stage, std::uint64_t programHash) {
    if (!settings.enabled) return false;
    if (stage != ShaderRecompiler::ShaderStage::Compute && !settings.graphics) return false;
    if (stage == ShaderRecompiler::ShaderStage::Mesh) return false;
    return settings.programs.empty() || Downgrades::ListedHash(settings.programs, programHash);
}

void Apply(ShaderRecompiler::RecompileRequest& request, std::uint64_t codeAddress) {
    const auto& settings = Current();
    if (!settings.enabled || !request.target.directResources || Installed() == nullptr) return;
    if (Lowers(settings, request.shader.stage, Downgrades::ProgramHash(codeAddress))) request.target.bindlessImages = true;
}

bool Served(const ShaderRecompiler::RecompileResult* result, const ShaderRecompiler::CompiledShaderInfo& compiled) {
    return result != nullptr && result->bindlessHeap && Materializer::BindlessServesTables(compiled.info, compiled.stage);
}

bool RequestsFor(const Key& key, KeyRequests& out, std::string& refusal) {
    out = {};
    const auto id = static_cast<std::uint64_t>(key[Abi::InterfaceWord]) | (static_cast<std::uint64_t>(key[Abi::InterfaceWord + 1u]) << 32u);
    const auto found = Materializer::FindBindlessInterface(id);
    if (found == nullptr) {
        refusal = "no registered image interface";
        return false;
    }
    ShaderRecompiler::DescriptorValue descriptor;
    descriptor.dwordCount = Abi::DescriptorWords;
    std::copy_n(key.begin(), Abi::DescriptorWords, descriptor.dwords.begin());
    const auto match = Materializer::TryRuntimeImageMode(found->image, descriptor, found->modes);
    if (!match.mode.has_value() || *match.mode >= found->modes.size()) {
        refusal = "no runtime mode";
        return false;
    }
    const auto& mode = found->modes[*match.mode];
    out.mode = *match.mode;
    if (mode.constantSwizzle) {
        out.settled = true;
        return true;
    }
    if (found->image.resourceClass != ShaderRecompiler::ImageResourceClass::Sampled) {
        refusal = "storage image";
        return false;
    }
    if (mode.dimension == ShaderRecompiler::RdnaImageDimension::Dim2DMsaa || mode.dimension == ShaderRecompiler::RdnaImageDimension::Dim2DMsaaArray) {
        refusal = "multisampled image";
        return false;
    }
    if ((mode.emulatedCompare & ShaderRecompiler::EmulatedCompare::Enabled) != 0u) {
        refusal = "emulated compare";
        return false;
    }
    const auto kind = static_cast<std::uint32_t>(ShaderRecompiler::DescriptorBindingForImage(mode));
    if (kind < Heap::FirstImageKind || kind > Heap::LastSampledKind) {
        refusal = "not a sampled kind";
        return false;
    }
    out.image.kind = kind;
    std::copy_n(key.begin(), Abi::DescriptorWords, out.image.words.begin());
    if (mode.conversionFormat != ShaderRecompiler::IrBufferFormat::Invalid || mode.depthBits) out.image.words[3] = (out.image.words[3] & ~0xfffu) | ShaderRecompiler::ShaderImageIdentitySwizzle;
    if (Heap::NullImageWords(out.image.words)) out.image.flags = Heap::RequestFlag::Inactive;
    const auto samplerClass = key[Abi::SamplerClassWord];
    if (samplerClass == Bindless::NoSamplerClass) return true;
    if (samplerClass != Bindless::TableSamplerClass && samplerClass != Bindless::DirectSamplerClass) {
        refusal = "unknown sampler class";
        return false;
    }
    out.sampled = true;
    out.sampler.kind = Heap::SamplerKind;
    out.sampler.flags = Heap::RequestFlag::Sampler;
    std::copy_n(key.begin() + Abi::SamplerWord, Abi::SamplerWords, out.sampler.words.begin());
    if (samplerClass == Bindless::TableSamplerClass) {
        if ((out.sampler.words[0] & (1u << 15u)) != 0u) {
            refusal = "unnormalized table sampler";
            return false;
        }
        if (const auto reduction = (out.sampler.words[0] >> 29u) & 3u; reduction == 1u || reduction == 2u) {
            refusal = "reducing table sampler";
            return false;
        }
    }
    if (mode.depthCompare) out.sampler.flags |= Heap::RequestFlag::Compare;
    if (Materializer::RequiresPointSampler(mode)) {
        out.sampler.words[2] = Heap::PointFilterWord(out.sampler.words[2]);
        out.sampler.flags |= Heap::RequestFlag::Point;
    }
    return true;
}

std::vector<Use> UsesOf(const ShaderRecompiler::CompiledShaderInfo& compiled, const ShaderRecompiler::ResourceSnapshot& snapshot) {
    std::vector<Use> uses;
    const auto& info = compiled.info;
    for (std::uint32_t resource = 0; resource < info.images.size(); ++resource) {
        if (!Materializer::BindlessImage(info, compiled.stage, resource)) continue;
        const auto id = Materializer::BindlessInterfaceId(info.images[resource], info.runtimeImageModes[resource]);
        for (const auto& pair : info.sampledPairs) {
            if (pair.image != resource || pair.sampler >= info.samplers.size() || info.samplers[pair.sampler].table != ShaderRecompiler::NoTable) continue;
            Use use{id, Bindless::DirectSamplerClass, {}};
            if (pair.sampler < snapshot.samplers.size()) std::copy_n(snapshot.samplers[pair.sampler].dwords.begin(), use.sampler.size(), use.sampler.begin());
            use.sampler[0] = DirectSamplerWord0(use.sampler[0]);
            uses.push_back(use);
        }
        if (!info.images[resource].sampledOnly) uses.push_back({id, Bindless::NoSamplerClass, {}});
    }
    std::ranges::sort(uses);
    uses.erase(std::unique(uses.begin(), uses.end()), uses.end());
    return uses;
}

std::uint32_t DirectSamplerWord0(std::uint32_t word) {
    return (word & ReductionBits) == ReductionBits ? word & ~ReductionBits : word;
}

StreamKey Hashed(const Key& key) {
    return {key, Abi::Hash(key)};
}

std::shared_ptr<const KeySet> FormKeys(const ShaderRecompiler::IrResourcePlan& plan, const ShaderRecompiler::CompiledShaderInfo& compiled, const ShaderRecompiler::ResourceSnapshot& snapshot, std::span<const std::uint32_t> userData, std::uint64_t shaderBase, const TableSource& source, FormNotes& notes) {
    const auto columns = columnsOf(plan, compiled, snapshot, userData, shaderBase, source, notes);
    return keysOf(columns, source, notes);
}

TableSource GuestTables() {
    return {&guestRead, nullptr};
}

std::shared_ptr<const KeySet> StageKeys(const ShaderRecompiler::IrResourcePlan& plan, const ShaderRecompiler::CompiledShaderInfo& compiled, const ShaderRecompiler::ResourceSnapshot& snapshot, std::span<const std::uint32_t> userData, std::uint64_t codeAddress) {
    auto& tally = formTally();
    tally.sets.fetch_add(1u, std::memory_order_relaxed);
    FormNotes notes;
    const auto source = GuestTables();
    const auto columns = columnsOf(plan, compiled, snapshot, userData, codeAddress, source, notes);
    std::shared_ptr<const KeySet> set;
    if (!columns.empty()) {
        std::vector<std::uint64_t> signature;
        signature.push_back(reinterpret_cast<std::uintptr_t>(&plan));
        for (const auto& ref : columns) {
            signature.push_back(reinterpret_cast<std::uintptr_t>(ref.column));
            for (const auto word : ref.heap) signature.push_back(word);
            signature.push_back(ref.narrowed ? ref.domain.size() : ~std::uint64_t{0});
            for (const auto value : ref.domain) signature.push_back(value);
            for (const auto& use : ref.uses) {
                signature.push_back(use.interfaceId);
                signature.push_back(use.samplerClass);
                for (const auto word : use.sampler) signature.push_back(word);
            }
        }
        std::uint64_t hash = 0xcbf29ce484222325ull;
        for (const auto word : signature) hash = (hash ^ word) * 0x100000001b3ull;
        auto& memos = keyMemos();
        const auto serial = Events::Shared().Serial();
        {
            std::lock_guard lock(memos.mutex);
            if (const auto found = memos.entries.find(hash); found != memos.entries.end() && found->second.signature == signature && memoCurrent(found->second, serial)) {
                found->second.serial = serial;
                set = found->second.set;
                tally.memoHits.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        if (set == nullptr) {
            const auto skippedBefore = notes.skipped;
            set = keysOf(columns, source, notes);
            tally.tables.fetch_add(notes.tables, std::memory_order_relaxed);
            tally.keys.fetch_add(set->keys.size(), std::memory_order_relaxed);
            const bool settled = notes.skipped[static_cast<std::size_t>(TableSkip::GpuWritten)] == skippedBefore[static_cast<std::size_t>(TableSkip::GpuWritten)] && notes.skipped[static_cast<std::size_t>(TableSkip::Unreadable)] == skippedBefore[static_cast<std::size_t>(TableSkip::Unreadable)];
            if (settled) {
                std::lock_guard lock(memos.mutex);
                if (memos.entries.size() >= KeyMemos) memos.entries.clear();
                memos.entries[hash] = {std::move(signature), set, std::move(notes.ranges), serial};
            }
        }
    }
    bool skipped = false;
    for (std::size_t reason = 0; reason < TableSkips; ++reason) {
        if (notes.skipped[reason] == 0u) continue;
        skipped = true;
        tally.skipped[reason].fetch_add(notes.skipped[reason], std::memory_order_relaxed);
    }
    if (skipped && Downgrades::Active()) Downgrades::Note(codeAddress, Downgrades::Kind::GpuImageKeysSkipped, 0u, "a T# table the CPU cannot read keeps the GPU image miss path");
    if (set == nullptr || set->keys.empty()) return nullptr;
    return set;
}

FormTotals FormCounts() {
    const auto& tally = formTally();
    FormTotals totals;
    totals.sets = tally.sets.load(std::memory_order_relaxed);
    totals.memoHits = tally.memoHits.load(std::memory_order_relaxed);
    totals.tables = tally.tables.load(std::memory_order_relaxed);
    totals.keys = tally.keys.load(std::memory_order_relaxed);
    for (std::size_t reason = 0; reason < TableSkips; ++reason) totals.skipped[reason] = tally.skipped[reason].load(std::memory_order_relaxed);
    return totals;
}

std::size_t Primer::WordsHash::operator()(const std::array<std::uint32_t, 8>& words) const {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto word : words) hash = (hash ^ word) * 0x100000001b3ull;
    return static_cast<std::size_t>(hash);
}

void Primer::Note(const std::array<std::uint32_t, 8>& words) {
    if (Heap::NullImageWords(words)) return;
    struct CacheSlot {
        const Primer* owner = nullptr;
        std::array<std::uint32_t, 8> words{};
    };
    static FastTls<std::array<CacheSlot, 256>> cacheTls;
    auto& cache = cacheTls.Get();
    const auto slot = static_cast<std::size_t>(((words[0] ^ words[1] ^ words[2] ^ words[3] ^ words[4] ^ words[5] ^ words[6] ^ words[7]) * 0x9e3779b1u) >> 24u) & 255u;
    auto& cached = cache[slot];
    if (cached.owner == this && cached.words == words) return;
    cached.owner = this;
    cached.words = words;
    std::array<std::uint32_t, 8> masked{};
    for (std::uint32_t word = 0; word < masked.size(); ++word) masked[word] = Bindless::MaskedDescriptorWord(word, words[word]);
    std::lock_guard lock(mutex);
    if (!seen.insert(masked).second) return;
    log.push_back(masked);
    while (log.size() > bound) {
        seen.erase(log.front());
        log.pop_front();
        ++first;
    }
    endCount.store(first + log.size(), std::memory_order_release);
}

std::uint64_t Primer::End() const {
    return endCount.load(std::memory_order_acquire);
}

std::uint64_t Primer::Begin() const {
    std::lock_guard lock(mutex);
    return first;
}

std::vector<std::array<std::uint32_t, 8>> Primer::Since(std::uint64_t from, std::size_t limit, std::uint64_t& next) const {
    std::lock_guard lock(mutex);
    std::vector<std::array<std::uint32_t, 8>> out;
    auto at = std::max(from, first);
    const auto end = first + log.size();
    while (at < end && out.size() < limit) out.push_back(log[static_cast<std::size_t>(at++ - first)]);
    next = at;
    return out;
}

Primer& SharedPrimer() {
    static Primer primer;
    return primer;
}

void NoteDescriptor(const std::array<std::uint32_t, 8>& words) {
    if (!Current().enabled) return;
    SharedPrimer().Note(words);
}

std::size_t Directory::KeyHash::operator()(const Key& key) const {
    return Abi::Hash(key);
}

Directory::Directory(std::uint32_t buckets, std::uint32_t maxBuckets) : keys(buckets, maxBuckets) {}

void Directory::Advance(std::uint64_t frame, std::uint64_t serial) {
    if (frame != now) ++epoch;
    now = frame;
    openSerial = serial;
}

bool Directory::Ordered(const Key& key) const {
    const auto found = entries.find(key);
    return found != entries.end() && found->second.ordered;
}

void Directory::noteInsertion(const Key& key, Graphics::DeviceImageKeys::Insertion insertion, PassCause cause) {
    ++epoch;
    if (insertion == Graphics::DeviceImageKeys::Insertion::Inserted) {
        if (const auto bucket = keys.BucketOf(key); bucket.has_value()) inserted.push_back(*bucket);
        return;
    }
    noteCause(cause);
}

void Directory::rememberEvicted(std::span<const Key> evictedKeys) {
    for (const auto& key : evictedKeys) {
        if (!evicted.insert(key).second) continue;
        evictedOrder.push_back(key);
        while (evictedOrder.size() > EvictedMemory) {
            evicted.erase(evictedOrder.front());
            evictedOrder.pop_front();
        }
    }
}

std::optional<std::uint64_t> Directory::LastUsed(const Key& key) const {
    const auto found = entries.find(key);
    if (found == entries.end()) return std::nullopt;
    return found->second.lastUsed;
}

void Directory::Want(const Key& key, bool missed) {
    if (entries.contains(key)) return;
    const auto [found, inserted] = queued.try_emplace(key, missed);
    if (!inserted) {
        found->second = found->second || missed;
        return;
    }
    wanted.push_back(key);
}

void Directory::Register(std::span<const Use> registered) {
    for (const auto& use : registered) {
        if (std::ranges::any_of(uses, [&](const Registered& known) { return known.use == use; })) continue;
        uses.push_back({use, 0u});
    }
}

std::size_t Directory::Prime(const Primer& primer, std::size_t budget) {
    if (primeFrame != now) {
        primeFrame = now;
        primedThisFrame = 0;
    }
    const auto end = primer.End();
    if (end == primedEnd && uses.size() == primedUses) return 0u;
    const auto ceiling = Capacity() / 2u;
    const auto occupied = entries.size() + wanted.size();
    if (occupied >= ceiling || primedThisFrame >= budget) return 0u;
    budget = std::min(budget - primedThisFrame, ceiling - occupied);
    const auto granted = budget;
    std::size_t primed = 0;
    bool caughtUp = true;
    for (auto& registered : uses) {
        if (registered.cursor >= end) continue;
        if (budget == 0u) {
            caughtUp = false;
            break;
        }
        std::uint64_t next = registered.cursor;
        const auto words = primer.Since(registered.cursor, budget, next);
        registered.cursor = next;
        if (next < end) caughtUp = false;
        budget -= std::min(budget, words.size());
        for (const auto& descriptor : words) {
            const auto key = Bindless::MakeKey(std::span<const std::uint32_t, Abi::DescriptorWords>(descriptor.data(), Abi::DescriptorWords), registered.use.interfaceId, registered.use.samplerClass, std::span<const std::uint32_t, Abi::SamplerWords>(registered.use.sampler.data(), Abi::SamplerWords));
            if (entries.contains(key) || queued.contains(key)) continue;
            KeyRequests requests;
            std::string refusal;
            if (!RequestsFor(key, requests, refusal)) continue;
            Want(key);
            ++primed;
        }
    }
    if (caughtUp) {
        primedEnd = end;
        primedUses = uses.size();
    }
    primedThisFrame += granted - budget;
    counts.primed += primed;
    return primed;
}

bool Directory::bindKey(const Key& key, Wanting wanting, const Binder& binder, std::vector<Key>& later) {
    const bool missed = wanting == Wanting::Missed;
    const bool primed = wanting == Wanting::Primed;
    if (entries.contains(key)) return false;
    if (primed && entries.size() >= Capacity() / 2u) {
        ++counts.primeSkips;
        return false;
    }
    if (!primed && entries.size() >= Capacity()) static_cast<void>(evictOldest(Capacity() / 2u));
    if (entries.size() >= Capacity()) {
        ++counts.full;
        clearSeen = true;
        return false;
    }
    KeyRequests requests;
    std::string refusal;
    Bound result;
    Graphics::DeviceImageValue value;
    bool refused = false;
    if (!RequestsFor(key, requests, refusal)) {
        refused = true;
    } else {
        requests.creates = missed;
        const bool ready = requests.settled || binder(requests, result, refusal);
        requests.creates = false;
        if (!ready) {
            if (refusal == ClearedDepth) {
                ++counts.clearedDepths;
                clearSeen = true;
            } else if (missed) {
                ++counts.unbound;
                later.push_back(key);
            } else {
                ++counts.unheld;
            }
            return false;
        }
    }
    value.mode = requests.mode;
    if (refused) {
        value.fault = RefusedFault;
        value.samplerSlot = 0u;
        ++counts.refusals;
    } else {
        value.slot = result.slot;
        value.samplerSlot = result.samplerSlot;
    }
    auto insertion = keys.Insert(key, value);
    if (insertion == Graphics::DeviceImageKeys::Insertion::Full && purge() != 0u) insertion = keys.Insert(key, value);
    if (insertion == Graphics::DeviceImageKeys::Insertion::Full) {
        ++counts.full;
        clearSeen = true;
        return false;
    }
    if (dead.erase(key) != 0u) ++counts.revived;
    else if (insertion == Graphics::DeviceImageKeys::Insertion::Updated) ++counts.updates;
    else ++counts.inserts;
    noteInsertion(key, insertion, PassCause::Miss);
    if (const auto previous = retired.find(key); previous != retired.end()) {
        ++counts.reinserts;
        retired.erase(previous);
    }
    indexSource(key, result.source, static_cast<bool>(result.current));
    const bool noBacking = refused || requests.settled || (requests.image.flags & Heap::RequestFlag::Inactive) != 0u;
    if (const auto existing = entries.find(key); existing != entries.end()) unindexLiveSpan(existing->second.bound, existing->second.noBacking);
    auto& stored = entries[key];
    stored = {std::move(result), requests, now, false, 0u, noBacking};
    indexLiveSpan(stored.bound, stored.noBacking);
    ++spanVersion;
    learnReady(key, stored.bound, missed);
    return true;
}

std::size_t Directory::Bind(const Binder& binder, std::size_t budget) {
    std::size_t bound = 0;
    std::vector<Key> later;
    while (!wanted.empty() && budget != 0u) {
        const auto key = wanted.front();
        wanted.pop_front();
        bool missed = false;
        if (const auto found = queued.find(key); found != queued.end()) {
            missed = found->second;
            queued.erase(found);
        }
        --budget;
        if (bindKey(key, missed ? Wanting::Missed : Wanting::Primed, binder, later)) ++bound;
    }
    if (!later.empty()) clearSeen = true;
    return bound;
}

void Directory::learnReady(const Key& key, const Bound& bound, bool missed) {
    Key form;
    if (bound.kind == ImageKind::Depth) {
        if ((KeyAddress(key) & ~std::uint64_t{0xffffu}) != (bound.address & ~std::uint64_t{0xffffu})) return;
        form = KeyAt(key, 0u);
    } else if (bound.kind == ImageKind::Color) {
        if (!missed || KeyAddress(key) != bound.address) return;
        form = KeyMovedTo(key, 0u);
    } else {
        return;
    }
    const std::tuple shape{bound.kind, bound.format, bound.width, bound.height};
    auto found = readyKeys.find(shape);
    if (found == readyKeys.end()) {
        if (readyKeys.size() >= ReadyShapes) return;
        found = readyKeys.try_emplace(shape).first;
    }
    auto& known = found->second;
    if (std::ranges::find(known, form) != known.end()) return;
    if (known.size() >= ReadyShapeKeys) known.pop_front();
    known.push_back(form);
}

bool Directory::ReadsAny(std::span<const ReadyImage> ready) const {
    return std::ranges::any_of(ready, [this](const ReadyImage& image) { return readyKeys.contains({image.kind, image.format, image.width, image.height}); });
}

std::size_t Directory::BindReady(std::span<const ReadyImage> ready, const Binder& binder, std::uint64_t serial) {
    std::size_t bound = 0;
    std::vector<Key> stale;
    std::vector<Key> later;
    for (const auto& image : ready) {
        ++counts.imagesReady;
        const auto shape = readyKeys.find({image.kind, image.format, image.width, image.height});
        if (shape == readyKeys.end()) continue;
        const std::vector<Key> forms(shape->second.begin(), shape->second.end());
        for (const auto& form : forms) {
            const auto key = image.kind == ImageKind::Depth ? KeyAt(form, image.address) : KeyMovedTo(form, image.address);
            const auto found = entries.find(key);
            if (found == entries.end()) {
                bound += bindKey(key, Wanting::Ready, binder, later) ? 1u : 0u;
                continue;
            }
            const auto outcome = checkEntry(key, found->second, serial, binder, false, PassCause::Check);
            if (outcome == Recheck::Failed) stale.push_back(key);
            else if (outcome != Recheck::Current) ++bound;
        }
    }
    static_cast<void>(retireStale(stale, serial, binder));
    counts.readyKeys += bound;
    return bound;
}

void Directory::indexSource(const Key& key, const void* source, bool hasCurrent) {
    if (source != nullptr) bySource[source].push_back(key);
    else if (hasCurrent) unsourcedChecked.insert(key);
}

void Directory::unindexSource(const Key& key, const void* source) {
    if (source == nullptr) {
        unsourcedChecked.erase(key);
        return;
    }
    const auto found = bySource.find(source);
    if (found == bySource.end()) return;
    auto& bound = found->second;
    bound.erase(std::remove(bound.begin(), bound.end(), key), bound.end());
    if (bound.empty()) bySource.erase(found);
}

void Directory::indexLiveSpan(const Bound& bound, bool noBacking) {
    if (noBacking) return;
    if (bound.address == 0u || bound.bytes == 0u) {
        ++unboundedLiveCount;
        return;
    }
    const std::uint64_t begin = bound.address;
    const std::uint64_t end = bound.bytes > (~std::uint64_t{0} - begin) ? ~std::uint64_t{0} : (begin + bound.bytes);
    const auto addSpan = [begin, end](std::vector<LiveSpanCount>& list) {
        for (auto& span : list) {
            if (span.begin == begin && span.end == end) {
                ++span.count;
                return;
            }
        }
        list.push_back({begin, end, 1u});
    };
    if (bound.bytes > LargeLiveSpanBytes) {
        addSpan(largeLiveSpans);
        return;
    }
    const std::uint64_t firstBucket = begin >> LiveBucketShift;
    const std::uint64_t lastBucket = (end - 1u) >> LiveBucketShift;
    for (std::uint64_t bucket = firstBucket; bucket <= lastBucket; ++bucket) {
        addSpan(liveBuckets[bucket]);
    }
}

void Directory::unindexLiveSpan(const Bound& bound, bool noBacking) {
    if (noBacking) return;
    if (bound.address == 0u || bound.bytes == 0u) {
        if (unboundedLiveCount != 0u) --unboundedLiveCount;
        return;
    }
    const std::uint64_t begin = bound.address;
    const std::uint64_t end = bound.bytes > (~std::uint64_t{0} - begin) ? ~std::uint64_t{0} : (begin + bound.bytes);
    const auto removeSpan = [begin, end](std::vector<LiveSpanCount>& list) {
        for (std::size_t index = 0; index < list.size(); ++index) {
            if (list[index].begin == begin && list[index].end == end) {
                if (--list[index].count == 0u) {
                    if (index + 1u < list.size()) list[index] = list.back();
                    list.pop_back();
                }
                return;
            }
        }
    };
    if (bound.bytes > LargeLiveSpanBytes) {
        removeSpan(largeLiveSpans);
        return;
    }
    const std::uint64_t firstBucket = begin >> LiveBucketShift;
    const std::uint64_t lastBucket = (end - 1u) >> LiveBucketShift;
    for (std::uint64_t bucket = firstBucket; bucket <= lastBucket; ++bucket) {
        const auto found = liveBuckets.find(bucket);
        if (found == liveBuckets.end()) continue;
        removeSpan(found->second);
        if (found->second.empty()) liveBuckets.erase(found);
    }
}

std::size_t Directory::retireKeys(std::span<const Key> dropped, std::uint64_t serial) {
    Graphics::DeviceImageValue gone;
    gone.samplerSlot = DeadSamplerSlot;
    std::size_t count = 0;
    for (const auto& key : dropped) {
        auto found = entries.find(key);
        if (found == entries.end()) continue;
        static_cast<void>(keys.Insert(key, gone));
        dead.insert(key);
        unindexSource(key, found->second.bound.source);
        unindexLiveSpan(found->second.bound, found->second.noBacking);
        held.push_back({serial, std::move(found->second.bound)});
        entries.erase(found);
        ++count;
    }
    if (count != 0u) {
        clearSeen = true;
        ++epoch;
        ++spanVersion;
    }
    return count;
}

std::size_t Directory::retire(const std::function<bool(const Key&)>& drop, std::uint64_t serial) {
    std::vector<Key> dropped;
    for (const auto& [key, entry] : entries) {
        if (drop(key)) dropped.push_back(key);
    }
    const auto count = retireKeys(dropped, serial);
    if (count != 0u) noteCause(PassCause::Evict);
    rememberEvicted(dropped);
    return count;
}

std::size_t Directory::Retire(const std::function<bool(const Key&)>& drop, std::uint64_t serial) {
    std::vector<Key> dropped;
    for (const auto& [key, entry] : entries) {
        if (drop(key)) dropped.push_back(key);
    }
    const auto count = retireKeys(dropped, serial);
    if (count != 0u) noteCause(PassCause::Check);
    for (const auto& key : dropped) ++retired[key];
    counts.retires += count;
    return count;
}

std::size_t Directory::purge() {
    if (dead.empty()) return 0u;
    const auto dropped = keys.Retain([&](const Key& key) { return !dead.contains(key); });
    dead.clear();
    compactedFrame = now;
    ++counts.compactions;
    return dropped;
}

std::size_t Directory::Compact() {
    if (dead.empty() || now < compactedFrame + UnusedFrames || dead.size() * 4u < keys.Entries()) return 0u;
    return purge();
}

std::size_t Directory::evictOldest(std::size_t target) {
    if (entries.size() <= target) return 0u;
    std::vector<std::pair<std::uint64_t, const Key*>> ages;
    ages.reserve(entries.size());
    for (const auto& [key, entry] : entries) ages.emplace_back(entry.lastUsed, &key);
    const auto count = entries.size() - target;
    std::nth_element(ages.begin(), ages.begin() + static_cast<std::ptrdiff_t>(count), ages.end());
    std::unordered_set<Key, KeyHash> oldest;
    for (std::size_t at = 0; at < count; ++at) oldest.insert(*ages[at].second);
    const auto evictedCount = retire([&](const Key& key) { return oldest.contains(key); }, openSerial);
    counts.evictedPressure += evictedCount;
    return evictedCount;
}

std::size_t Directory::Evict() {
    const auto cap = Capacity();
    if (entries.size() * 4u <= cap * 3u) return 0u;
    return evictOldest(cap / 2u);
}

std::size_t Directory::NoteUsed(std::span<const std::uint32_t> used, std::uint64_t layout) {
    if (layout != keys.Layout() || used.size() != keys.Buckets()) {
        ++counts.staleReads;
        return 0u;
    }
    ++counts.usedReads;
    std::size_t read = 0;
    for (auto& [key, entry] : entries) {
        const auto bucket = keys.BucketOf(key);
        if (!bucket.has_value() || used[*bucket] == 0u) continue;
        entry.lastUsed = std::max(entry.lastUsed, Abi::StampedFrame(used[*bucket], now));
        ++read;
    }
    counts.stampsRead += read;
    const auto cap = Capacity();
    if (entries.size() * 4u <= cap * 3u) return read;
    std::vector<std::pair<std::uint64_t, const Key*>> unused;
    for (const auto& [key, entry] : entries) {
        if (now >= entry.lastUsed + UnusedFrames) unused.emplace_back(entry.lastUsed, &key);
    }
    std::ranges::sort(unused, [](const auto& left, const auto& right) { return left.first < right.first; });
    std::vector<Key> dropped;
    for (const auto& [lastUsed, key] : unused) {
        if ((entries.size() - dropped.size()) * 4u <= cap * 3u) break;
        dropped.push_back(*key);
    }
    const auto evictedCount = retireKeys(dropped, openSerial);
    if (evictedCount != 0u) noteCause(PassCause::Evict);
    rememberEvicted(dropped);
    counts.evictedUnused += evictedCount;
    return read;
}

Directory::Recheck Directory::checkEntry(const Key& key, Entry& entry, std::uint64_t serial, const Binder& binder, bool creates, PassCause cause) {
    if (!entry.bound.current || entry.bound.current()) return Recheck::Current;
    if (!binder) return Recheck::Failed;
    Bound fresh;
    std::string refusal;
    entry.requests.creates = creates;
    const bool bound = binder(entry.requests, fresh, refusal);
    entry.requests.creates = false;
    if (!bound) return Recheck::Failed;
    const auto oldSource = entry.bound.source;
    const bool oldHadCurrent = static_cast<bool>(entry.bound.current);
    Recheck outcome = Recheck::Refreshed;
    if (fresh.slot == entry.bound.slot && fresh.samplerSlot == entry.bound.samplerSlot) {
        unindexLiveSpan(entry.bound, entry.noBacking);
        if (fresh.owner != entry.bound.owner || fresh.slotOwner != entry.bound.slotOwner || fresh.samplerOwner != entry.bound.samplerOwner) held.push_back({serial, std::move(entry.bound)});
        entry.bound = std::move(fresh);
        indexLiveSpan(entry.bound, entry.noBacking);
        ++counts.refreshes;
    } else {
        Graphics::DeviceImageValue value;
        value.slot = fresh.slot;
        value.mode = entry.requests.mode;
        value.samplerSlot = fresh.samplerSlot;
        if (keys.Insert(key, value) == Graphics::DeviceImageKeys::Insertion::Full) return Recheck::Failed;
        noteCause(cause);
        unindexLiveSpan(entry.bound, entry.noBacking);
        held.push_back({serial, std::move(entry.bound)});
        entry.bound = std::move(fresh);
        indexLiveSpan(entry.bound, entry.noBacking);
        ++counts.updates;
        outcome = Recheck::Updated;
    }
    ++epoch;
    ++spanVersion;
    if (entry.bound.source != oldSource || (oldSource == nullptr && static_cast<bool>(entry.bound.current) != oldHadCurrent)) {
        unindexSource(key, oldSource);
        indexSource(key, entry.bound.source, static_cast<bool>(entry.bound.current));
    }
    return outcome;
}

bool Directory::SetCurrent(const KeySet& set, std::uint64_t events) {
    if (set.keys.empty()) return true;
    const auto known = checkedSets.find(set.id);
    if (known == checkedSets.end() || known->second.epoch != epoch) return false;
    if (known->second.events == events) return true;
    if (known->second.hasUnrangedRefresh || Events::Shared().RegionsChangedSince(known->second.regions, known->second.events)) return false;
    known->second.events = events;
    return true;
}

std::size_t Directory::BindInOrder(const KeySet& set, const Binder& binder, std::uint64_t serial, std::uint64_t events) {
    if (set.keys.empty()) return 0u;
    if (SetCurrent(set, events)) {
        ++counts.setsCurrent;
        counts.keysChecked += set.keys.size();
        counts.keysCurrent += set.keys.size();
        return 0u;
    }
    std::size_t changed = 0;
    bool settled = true;
    std::vector<Key> stale;
    for (const auto& streamKey : set.keys) {
        ++counts.keysChecked;
        const auto found = entries.find(Probe{&streamKey.key, streamKey.hash});
        if (found != entries.end()) {
            auto& entry = found->second;
            entry.ordered = true;
            entry.lastUsed = now;
            const auto outcome = checkEntry(streamKey.key, entry, serial, binder, true, PassCause::SlotChange);
            switch (outcome) {
                case Recheck::Current:
                    if (entry.cleanEvents != events) {
                        if (entry.bound.refresh && entry.bound.refresh()) {
                            ++refreshed;
                            ++counts.bytesRefreshed;
                        }
                        entry.cleanEvents = events;
                    }
                    ++counts.keysCurrent;
                    break;
                case Recheck::Refreshed:
                    entry.cleanEvents = events;
                    ++counts.keysRefreshed;
                    ++changed;
                    break;
                case Recheck::Updated:
                    entry.cleanEvents = events;
                    ++counts.keysRebound;
                    ++changed;
                    break;
                case Recheck::Failed:
                    stale.push_back(streamKey.key);
                    ++counts.keysUnbound;
                    settled = false;
                    break;
            }
            continue;
        }
        KeyRequests requests;
        std::string refusal;
        Bound result;
        Graphics::DeviceImageValue value;
        bool refused = false;
        if (!RequestsFor(streamKey.key, requests, refusal)) {
            refused = true;
        } else {
            requests.creates = true;
            const bool ready = requests.settled || binder(requests, result, refusal);
            requests.creates = false;
            if (!ready) {
                if (refusal == ClearedDepth) {
                    ++counts.clearedDepths;
                    clearSeen = true;
                } else {
                    ++counts.keysUnbound;
                    ++counts.unbound;
                }
                settled = false;
                continue;
            }
        }
        value.mode = requests.mode;
        if (refused) {
            value.fault = RefusedFault;
            ++counts.refusals;
        } else {
            value.slot = result.slot;
            value.samplerSlot = result.samplerSlot;
        }
        if (entries.size() >= Capacity()) static_cast<void>(evictOldest(Capacity() / 2u));
        auto insertion = entries.size() >= Capacity() ? Graphics::DeviceImageKeys::Insertion::Full : keys.Insert(streamKey.key, value);
        if (insertion == Graphics::DeviceImageKeys::Insertion::Full && purge() != 0u) insertion = keys.Insert(streamKey.key, value);
        if (insertion == Graphics::DeviceImageKeys::Insertion::Full) {
            ++counts.keysFull;
            ++counts.full;
            settled = false;
            continue;
        }
        if (dead.erase(streamKey.key) != 0u) {
            ++counts.revived;
            noteInsertion(streamKey.key, Graphics::DeviceImageKeys::Insertion::Updated, PassCause::SlotChange);
        } else {
            ++counts.inserts;
            noteInsertion(streamKey.key, insertion, PassCause::SlotChange);
        }
        if (const auto previous = retired.find(streamKey.key); previous != retired.end()) {
            ++counts.reinserts;
            retired.erase(previous);
        }
        indexSource(streamKey.key, result.source, static_cast<bool>(result.current));
        const bool noBacking = refused || requests.settled || (requests.image.flags & Heap::RequestFlag::Inactive) != 0u;
        if (const auto existing = entries.find(streamKey.key); existing != entries.end()) unindexLiveSpan(existing->second.bound, existing->second.noBacking);
        auto& stored = entries[streamKey.key];
        stored = {std::move(result), requests, now, true, events, noBacking};
        learnReady(streamKey.key, stored.bound, false);
        indexLiveSpan(stored.bound, stored.noBacking);
        ++spanVersion;
        ++counts.keysInserted;
        ++changed;
    }
    if (!stale.empty()) {
        const auto dropped = retireKeys(stale, serial);
        if (dropped != 0u) noteCause(PassCause::SlotChange);
        for (const auto& key : stale) ++retired[key];
        counts.retires += dropped;
    }
    if (settled) {
        if (checkedSets.size() >= CheckedSets) checkedSets.clear();
        std::vector<std::uint32_t> regions;
        bool hasUnrangedRefresh = false;
        for (const auto& streamKey : set.keys) {
            const auto found = entries.find(Probe{&streamKey.key, streamKey.hash});
            if (found == entries.end() || !found->second.bound.refresh) continue;
            if (found->second.bound.bytes != 0u) Events::ChangeLog::AppendRegions(found->second.bound.address, found->second.bound.bytes, regions);
            else hasUnrangedRefresh = true;
        }
        if (hasUnrangedRefresh) {
            regions.clear();
        } else {
            std::ranges::sort(regions);
            regions.erase(std::unique(regions.begin(), regions.end()), regions.end());
        }
        checkedSets[set.id] = {epoch, events, std::move(regions), hasUnrangedRefresh};
    }
    return changed;
}

std::size_t Directory::retireStale(const std::vector<Key>& stale, std::uint64_t serial, const Binder& binder) {
    if (stale.empty()) return 0u;
    const auto dropped = retireKeys(stale, serial);
    if (dropped != 0u) noteCause(PassCause::Check);
    for (const auto& key : stale) ++retired[key];
    counts.retires += dropped;
    if (!binder) {
        for (const auto& key : stale) Want(key);
    }
    return dropped;
}

std::size_t Directory::Check(std::uint64_t serial, const Binder& binder, bool includeOrdered) {
    std::vector<Key> stale;
    for (auto& [key, entry] : entries) {
        if (entry.ordered && !includeOrdered) continue;
        if (checkEntry(key, entry, serial, binder, false, PassCause::Check) == Recheck::Failed) stale.push_back(key);
    }
    return retireStale(stale, serial, binder);
}

std::size_t Directory::CheckUnsourced(std::uint64_t serial, const Binder& binder) {
    if (unsourcedChecked.empty()) return 0u;
    std::vector<Key> candidates(unsourcedChecked.begin(), unsourcedChecked.end());
    std::vector<Key> stale;
    for (const auto& key : candidates) {
        const auto found = entries.find(key);
        if (found == entries.end() || found->second.ordered) continue;
        ++counts.rechecked;
        if (checkEntry(key, found->second, serial, binder, false, PassCause::Check) == Recheck::Failed) stale.push_back(key);
    }
    return retireStale(stale, serial, binder);
}

std::size_t Directory::CheckChanged(std::span<const void* const> sources, std::uint64_t serial, const Binder& binder) {
    std::vector<const void*> changed(sources.begin(), sources.end());
    std::ranges::sort(changed);
    changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
    std::vector<Key> candidates;
    for (const auto* source : changed) {
        const auto found = bySource.find(source);
        if (found != bySource.end()) candidates.insert(candidates.end(), found->second.begin(), found->second.end());
    }
    std::vector<Key> stale;
    for (const auto& key : candidates) {
        const auto found = entries.find(key);
        if (found == entries.end()) continue;
        ++counts.rechecked;
        if (checkEntry(key, found->second, serial, binder, false, PassCause::Check) == Recheck::Failed) stale.push_back(key);
    }
    return retireStale(stale, serial, binder);
}

std::size_t Directory::Release(std::uint64_t completedThrough) {
    std::size_t released = 0;
    while (!held.empty() && held.front().serial <= completedThrough) {
        held.pop_front();
        ++released;
    }
    counts.released += released;
    return released;
}

std::size_t Directory::Pending() const {
    return held.size();
}

void Directory::NoteMisses(std::span<const Graphics::DeviceImageMiss> misses) {
    counts.misses += misses.size();
    for (const auto& miss : misses) {
        if (const auto found = entries.find(miss.key); found != entries.end()) {
            found->second.lastUsed = now;
            ++counts.missesLive;
            continue;
        }
        if (retired.contains(miss.key)) ++counts.missesChanged;
        else if (evicted.contains(miss.key)) ++counts.missesEvicted;
        else ++counts.missesOther;
        Want(miss.key, true);
    }
}

DeviceTable::DeviceTable(const Graphics::Context& context, std::uint32_t ringCapacity) : context(context), ringCapacity(ringCapacity), rings(std::make_shared<Rings>()), coalesce(CoalesceEnabled()), frameRing(FrameRingEnabled()), prepareOnce(PrepareOnceEnabled()) {
    if (!context.bufferDeviceAddress) throw std::runtime_error("the device image table needs buffer device addresses");
    if (ringCapacity == 0u || ringCapacity > (1u << 20u)) throw std::runtime_error("the device image miss ring capacity must be 1 to 1048576 records");
    seenSlots = std::max<std::uint32_t>(MinSeenSlots, std::bit_ceil(ringCapacity * 4u));
    rings->capacity = ringCapacity;
    if (Current().keys) {
        try {
            header = std::make_shared<Graphics::Buffer>(context, Abi::HeaderWords * sizeof(std::uint32_t), DeviceUsage, MappedProperties);
            mapped = true;
        } catch (const std::exception&) {
            header.reset();
            mapped = false;
            Downgrades::Note(0u, Downgrades::Kind::GpuImageStreamTable, 0u, "no device-local host-visible memory: GPU image table inserts go through the command stream");
        }
    }
    if (header == nullptr) header = std::make_shared<Graphics::Buffer>(context, Abi::HeaderWords * sizeof(std::uint32_t), DeviceUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    seen = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(seenSlots) * sizeof(std::uint32_t), DeviceUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
}

std::shared_ptr<Graphics::Buffer> DeviceTable::tableBuffer(std::size_t bytes) const {
    return std::make_shared<Graphics::Buffer>(context, bytes, DeviceUsage, mapped ? MappedProperties : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
}

void DeviceTable::writeBucket(std::uint32_t bucket) {
    const auto words = directory.Keys().Words();
    const auto* from = words.data() + static_cast<std::size_t>(bucket) * Abi::BucketWords;
    auto* to = reinterpret_cast<std::uint32_t*>(table->Bytes().data()) + static_cast<std::size_t>(bucket) * Abi::BucketWords;
    std::memcpy(to, from, Abi::StateWord * sizeof(std::uint32_t));
    std::memcpy(to + Abi::SlotWord, from + Abi::SlotWord, (Abi::BucketWords - Abi::SlotWord) * sizeof(std::uint32_t));
    std::atomic_thread_fence(std::memory_order_seq_cst);
    std::atomic_ref<std::uint32_t>(to[Abi::StateWord]).store(from[Abi::StateWord], std::memory_order_release);
}

void DeviceTable::writeHeader(std::uint32_t first, std::span<const std::uint32_t> fields) {
    auto* to = reinterpret_cast<std::uint32_t*>(header->Bytes().data()) + first;
    for (std::size_t word = 0; word < fields.size(); ++word) std::atomic_ref<std::uint32_t>(to[word]).store(fields[word], std::memory_order_release);
}

DeviceTable::~DeviceTable() {
    if (installed().load(std::memory_order_acquire) == this) installed().store(nullptr, std::memory_order_release);
}

std::uint64_t DeviceTable::HeaderBuffer() const {
    return reinterpret_cast<std::uint64_t>(header->Handle());
}

std::uint64_t DeviceTable::HeaderBytes() const {
    return Abi::HeaderWords * sizeof(std::uint32_t);
}

void DeviceTable::Register(std::span<const Use> uses) {
    std::lock_guard lock(mutex);
    directory.Register(uses);
}

void DeviceTable::Served() {
    served.fetch_add(1u, std::memory_order_relaxed);
}

void DeviceTable::NoteEligible(bool readList, bool plan) {
    if (readList) readLists.fetch_add(1u, std::memory_order_relaxed);
    if (plan) plans.fetch_add(1u, std::memory_order_relaxed);
}

bool DeviceTable::Prepare(Graphics::Recorder& recorder, const Directory::Binder& binder, std::span<const OrderedKeys> ordered, std::span<const void* const> changed, bool changedOverflowed, PrepareNotes& notes, std::string& reason, std::uint64_t unsourcedStamp, const void* heapTag, std::span<const ReadyImage> ready) {
    std::unique_lock lock(mutex);
    try {
        const auto open = recorder.OpenSerial();
        const auto frame = ResidencyService::Get().Frame();
        const auto events = Events::Shared().Serial();
        const bool passOpen = recorder.RenderPassOpen();
        const bool heapChanged = heapTag != nullptr && (!heapTagSeen || heapTag != checkedHeapTag);
        const bool ringReady = ring != nullptr && (frameRing ? !ringNeedsSwap(frame) : (ringBatch == open));
        const bool readsReady = directory.ReadsAny(ready);
        if (prepareOnce && headerReady && !republish && ringReady && frame == preparedFrame && !pendingCheck && !pendingUnsourced && unsourcedStamp == checkedUnsourcedStamp && !heapChanged && !pendingClear && !pendingUsedReady && !readsReady && changed.empty() && !changedOverflowed && (passOpen || pendingChanged.empty()) && !rings->pending.load(std::memory_order_acquire) && directory.Wanted() == 0u && directory.Pending() == 0u) {
            bool allCurrent = true;
            for (const auto& stage : ordered) {
                if (stage.keys != nullptr && !directory.SetCurrent(*stage.keys, events)) {
                    allCurrent = false;
                    break;
                }
            }
            if (allCurrent) {
                if (keptBatch != open) {
                    recorder.Keep(table);
                    recorder.Keep(ring);
                    recorder.Keep(used);
                    keptBatch = open;
                }
                preparedBatch.store(open, std::memory_order_release);
                ++directory.Mutable().prepareFast;
                notes = {};
                return true;
            }
        }
        const bool held = (mapped || coalesce) && passOpen;
        auto& counts = directory.Mutable();
        directory.Advance(frame, open);
        directory.Release(recorder.CompletedThrough());
        std::vector<Graphics::DeviceImageMiss> misses;
        if (rings->pending.load(std::memory_order_acquire)) {
            std::lock_guard ringLock(rings->mutex);
            misses = Graphics::DistinctDeviceImageMisses(std::exchange(rings->misses, {}));
            if (std::exchange(rings->usedReady, false)) {
                pendingUsed = std::exchange(rings->used, {});
                pendingUsedLayout = rings->usedLayout;
                pendingUsedReady = true;
            }
            rings->pending.store(rings->clearSeen, std::memory_order_release);
        }
        const auto before = directory.Totals();
        if (pendingUsedReady && !held) {
            pendingUsedReady = false;
            static_cast<void>(directory.NoteUsed(std::exchange(pendingUsed, {}), pendingUsedLayout));
        }
        if (!misses.empty()) {
            missesSeen.fetch_add(misses.size(), std::memory_order_relaxed);
            directory.NoteMisses(misses);
        }
        static_cast<void>(directory.Prime(SharedPrimer(), PrimeBudget));
        if (!changed.empty() || changedOverflowed || heapChanged) directory.NoteRecordChanges();
        if (heapChanged) {
            checkedHeapTag = heapTag;
            heapTagSeen = true;
            pendingCheck = true;
            pendingOverflow = true;
        }
        if (changedOverflowed) {
            pendingCheck = true;
            pendingOverflow = true;
        }
        if (unsourcedStamp != checkedUnsourcedStamp) pendingUnsourced = true;
        if (pendingCheck && !held) {
            pendingCheck = false;
            pendingUnsourced = false;
            const bool overflow = std::exchange(pendingOverflow, false);
            checkedStamp = frame;
            checkedUnsourcedStamp = unsourcedStamp;
            static_cast<void>(directory.Check(open, binder, overflow));
            if (!pendingChanged.empty() || !changed.empty()) {
                pendingChanged.insert(pendingChanged.end(), changed.begin(), changed.end());
                static_cast<void>(directory.CheckChanged(pendingChanged, open, binder));
                pendingChanged.clear();
            }
        } else if (!held) {
            if (pendingUnsourced) {
                pendingUnsourced = false;
                checkedUnsourcedStamp = unsourcedStamp;
                static_cast<void>(directory.CheckUnsourced(open, binder));
            }
            if (!pendingChanged.empty() || !changed.empty()) {
                pendingChanged.insert(pendingChanged.end(), changed.begin(), changed.end());
                static_cast<void>(directory.CheckChanged(pendingChanged, open, binder));
                pendingChanged.clear();
            }
        } else if (held && !changed.empty()) {
            if (coalesce) {
                if (pendingChanged.size() + changed.size() > 4096u) {
                    pendingChanged.clear();
                    pendingOverflow = true;
                    pendingCheck = true;
                } else {
                    pendingChanged.insert(pendingChanged.end(), changed.begin(), changed.end());
                }
            } else {
                static_cast<void>(directory.CheckChanged(changed, open, binder));
            }
        }
        if (pendingCheck) ++counts.deferred;
        if (readsReady) static_cast<void>(directory.BindReady(ready, binder, open));
        for (const auto& stage : ordered) {
            if (stage.keys != nullptr) static_cast<void>(directory.BindInOrder(*stage.keys, stage.binder, open, events));
        }
        if (!held) {
            static_cast<void>(directory.Evict());
            static_cast<void>(directory.Compact());
        }
        if (!held || !coalesce) static_cast<void>(directory.Bind(binder, BindBudget));
        const auto& after = directory.Totals();
        notes.refused = after.refusals - before.refusals;
        notes.unbound = after.unbound - before.unbound;
        notes.full = after.full - before.full;
        notes.refreshed = directory.TakeRefreshed();
        if (!publish(recorder, notes.published)) {
            reason = "device image table publish failed";
            return false;
        }
        preparedFrame = frame;
    } catch (const std::exception& error) {
        reason = std::string("device image table: ") + error.what();
        return false;
    }
    lock.unlock();
    MaybeReport();
    return true;
}

bool DeviceTable::ringHasMisses() const {
    if (ring == nullptr) return true;
    const auto* words = reinterpret_cast<const std::uint32_t*>(ring->Bytes().data());
    return std::atomic_ref<const std::uint32_t>(words[Abi::RingCountWord]).load(std::memory_order_acquire) != 0u;
}

bool DeviceTable::ringNeedsSwap(std::uint64_t frame) const {
    if (ring == nullptr || ringFrame == ~std::uint64_t{0}) return true;
    if (frame == ringFrame) return false;
    if (ringHasMisses()) return true;
    return frame >= ringFrame && frame - ringFrame >= 64u;
}

std::array<std::uint32_t, 3> DeviceTable::assignRing(Graphics::Recorder& recorder, std::uint64_t batch, std::uint64_t frame) {
    std::shared_ptr<Graphics::Buffer> retiring;
    if (frameRing) retiring = std::move(ring);
    {
        std::lock_guard ringLock(rings->mutex);
        if (!rings->free.empty()) {
            ring = std::move(rings->free.back());
            rings->free.pop_back();
        } else {
            ring = std::make_shared<Graphics::Buffer>(context, ringWords(ringCapacity) * sizeof(std::uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        }
    }
    std::memset(ring->Bytes().data(), 0, Abi::RingRecordsWord * sizeof(std::uint32_t));
    ringBatch = batch;
    ringFrame = frame;
    ringStampFrame = frame;
    keptBatch = batch;
    preparedBatch.store(batch, std::memory_order_release);
    if (frameRing) {
        if (retiring != nullptr) {
            recorder.OnComplete([shared = rings, held = std::move(retiring)] { drain(shared, held); });
            recorder.OweHostRead();
        }
    } else {
        recorder.OnComplete([shared = rings, held = ring] { drain(shared, held); });
        recorder.OweHostRead();
    }
    if (discardBatch != batch) {
        recorder.OnDiscard([this] {
            std::lock_guard discardLock(mutex);
            republish = true;
            ringFrame = ~std::uint64_t{0};
            ringStampFrame = ~std::uint64_t{0};
            keptBatch = 0;
            preparedBatch.store(0u, std::memory_order_release);
        });
        discardBatch = batch;
    }
    const auto ringAddress = ring->DeviceAddress();
    return {static_cast<std::uint32_t>(ringAddress), static_cast<std::uint32_t>(ringAddress >> 32u), ringCapacity};
}

void DeviceTable::recordTableBarrier(void* commands, bool before) const {
    auto commandBuffer = static_cast<VkCommandBuffer>(commands);
    if (before) {
        const auto srcStage = coalesce ? (TableShaderStages | VK_PIPELINE_STAGE_TRANSFER_BIT) : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        Graphics::RecordMemoryBarrier(context, commandBuffer, srcStage, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        return;
    }
    const auto dstStage = coalesce ? TableShaderStages : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    Graphics::RecordMemoryBarrier(context, commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
}

void DeviceTable::PrepareBatch(Graphics::Recorder& recorder) {
    if (!coalesce || recorder.RenderPassOpen()) return;
    const auto batch = recorder.OpenSerial();
    if (preparedBatch.load(std::memory_order_acquire) == batch) return;
    std::lock_guard lock(mutex);
    if (!headerReady || republish || recorder.RenderPassOpen()) return;
    const auto frame = ResidencyService::Get().Frame();
    if (frameRing ? !ringNeedsSwap(frame) : (ringBatch == batch)) {
        if (frameRing && frame != ringStampFrame) {
            const std::array<std::uint32_t, 1> stamp{Abi::FrameStamp(frame)};
            if (mapped) writeHeader(Abi::HeaderFrameStamp, stamp);
            ringStampFrame = frame;
        }
        if (keptBatch != batch) {
            recorder.Keep(table);
            recorder.Keep(ring);
            recorder.Keep(used);
            keptBatch = batch;
        }
        preparedBatch.store(batch, std::memory_order_release);
        return;
    }
    const auto ringFields = assignRing(recorder, batch, frame);
    const std::array<std::uint32_t, 1> stamp{Abi::FrameStamp(frame)};
    const bool inFlight = recorder.CompletedThrough() + 1u < batch;
    if (!inFlight && mapped) {
        writeHeader(Abi::HeaderRingLow, ringFields);
        writeHeader(Abi::HeaderFrameStamp, stamp);
    } else {
        auto commands = recorder.Commands();
        recordTableBarrier(commands, true);
        context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, header->Handle(), Abi::HeaderRingLow * sizeof(std::uint32_t), sizeof(ringFields), ringFields.data());
        ++directory.Mutable().streamedRings;
        if (mapped) writeHeader(Abi::HeaderFrameStamp, stamp);
        else context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, header->Handle(), Abi::HeaderFrameStamp * sizeof(std::uint32_t), sizeof(stamp), stamp.data());
        recordTableBarrier(commands, false);
    }
    recorder.Keep(table);
    recorder.Keep(ring);
    recorder.Keep(used);
}

bool DeviceTable::publish(Graphics::Recorder& recorder, bool& published) {
    published = false;
    auto& keys = directory.Keys();
    const auto batch = recorder.OpenSerial();
    const auto frame = directory.Now();
    const bool discarded = std::exchange(republish, false);
    const bool assign = discarded || ring == nullptr || (frameRing ? ringNeedsSwap(frame) : ringBatch != batch);
    const bool grown = table == nullptr || keys.Buckets() != tableBuckets;
    const bool rebuilt = grown || discarded || keys.Rebuilt() || keys.Layout() != tableLayout;
    auto changed = keys.TakeChanged();
    auto inserted = directory.TakeInserted();
    const auto causes = directory.TakeCauses();
    bool clear = directory.TakeClearSeen() || std::exchange(pendingClear, false);
    {
        std::lock_guard ringLock(rings->mutex);
        clear = std::exchange(rings->clearSeen, false) || clear;
    }
    auto& counts = directory.Mutable();
    ++counts.publications;
    const bool passOpen = recorder.RenderPassOpen();
    if (!assign && keptBatch != batch) {
        recorder.Keep(table);
        recorder.Keep(ring);
        recorder.Keep(used);
        keptBatch = batch;
    }
    const bool publishUsed = directory.Live() * 4u >= directory.Capacity() * 3u;
    if (mapped && !rebuilt && publishUsed == usedPublished) {
        bool streamRing = false;
        const bool inFlight = recorder.CompletedThrough() + 1u < batch;
        std::array<std::uint32_t, 3> ringFields{};
        std::ranges::sort(inserted);
        std::vector<std::uint32_t> streamed;
        for (const auto bucket : changed) {
            if (!inFlight && std::ranges::binary_search(inserted, bucket)) {
                writeBucket(bucket);
                ++counts.directBuckets;
            } else {
                streamed.push_back(bucket);
            }
        }
        changed = std::move(streamed);
        if (assign) {
            ringFields = assignRing(recorder, batch, frame);
            streamRing = inFlight;
            if (!streamRing) writeHeader(Abi::HeaderRingLow, ringFields);
            const std::array<std::uint32_t, 1> stamp{Abi::FrameStamp(frame)};
            writeHeader(Abi::HeaderFrameStamp, stamp);
            recorder.Keep(table);
            recorder.Keep(ring);
            recorder.Keep(used);
        } else if (frameRing && frame != ringStampFrame) {
            const std::array<std::uint32_t, 1> stamp{Abi::FrameStamp(frame)};
            writeHeader(Abi::HeaderFrameStamp, stamp);
            ringStampFrame = frame;
        }
        const bool readback = usedPublished && used != nullptr && frame >= usedCopyFrame + UsedReadFrames;
        if (passOpen && (clear || readback)) {
            pendingClear = pendingClear || clear;
            clear = false;
        }
        const bool copyUsed = readback && !passOpen;
        if (changed.empty() && !clear && !copyUsed && !streamRing) return true;
        published = true;
        if (passOpen) {
            ++counts.passBreaks;
            const auto cause = !changed.empty() ? ((causes & causeBit(PassCause::SlotChange)) != 0u ? PassCause::SlotChange : (causes & causeBit(PassCause::Check)) != 0u ? PassCause::Check : (causes & causeBit(PassCause::Evict)) != 0u ? PassCause::Evict : PassCause::Miss) : streamRing ? PassCause::Batch : clear ? PassCause::Clear : PassCause::Readback;
            ++counts.passBreakCauses[static_cast<std::size_t>(cause)];
        }
        VkCommandBuffer commands = recorder.Commands();
        recordTableBarrier(commands, true);
        if (streamRing) {
            context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, header->Handle(), Abi::HeaderRingLow * sizeof(std::uint32_t), sizeof(ringFields), ringFields.data());
            ++counts.streamedRings;
        }
        if (copyUsed) {
            auto readbackBuffer = std::make_shared<Graphics::Buffer>(context, used->Size(), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            const VkBufferCopy region{0, 0, used->Size()};
            context.Resolved(&Graphics::DeviceFunctions::cmdCopyBuffer, "vkCmdCopyBuffer")(commands, used->Handle(), readbackBuffer->Handle(), 1, &region);
            recorder.OnComplete([shared = rings, readbackBuffer, layout = keys.Layout()] { readUsed(shared, readbackBuffer, layout); });
            recorder.OweHostRead();
            usedCopyFrame = frame;
        }
        if (clear) {
            context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, seen->Handle(), 0, VK_WHOLE_SIZE, 0u);
            ++counts.seenClears;
        }
        const auto words = keys.Words();
        for (std::size_t first = 0; first < changed.size();) {
            auto last = first;
            while (last + 1u < changed.size() && changed[last + 1u] == changed[last] + 1u && (last + 2u - first) * Abi::BucketBytes <= UpdateBufferBytes) ++last;
            const auto offset = static_cast<VkDeviceSize>(changed[first]) * Abi::BucketBytes;
            context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, table->Handle(), offset, static_cast<VkDeviceSize>(last + 1u - first) * Abi::BucketBytes, words.data() + static_cast<std::size_t>(changed[first]) * Abi::BucketWords);
            counts.bucketUpdates += last + 1u - first;
            first = last + 1u;
        }
        recorder.Keep(table);
        recorder.Keep(ring);
        recorder.Keep(used);
        recordTableBarrier(commands, false);
        return true;
    }
    if (!assign && !rebuilt && changed.empty() && !clear) return true;
    published = true;
    if (recorder.RenderPassOpen()) {
        ++counts.passBreaks;
        const auto cause = rebuilt ? PassCause::Rebuild : !inserted.empty() ? PassCause::Insert : !changed.empty() ? ((causes & causeBit(PassCause::SlotChange)) != 0u ? PassCause::SlotChange : (causes & causeBit(PassCause::Check)) != 0u ? PassCause::Check : (causes & causeBit(PassCause::Evict)) != 0u ? PassCause::Evict : PassCause::Miss) : clear ? PassCause::Clear : PassCause::Batch;
        ++counts.passBreakCauses[static_cast<std::size_t>(cause)];
    }
    VkCommandBuffer commands = recorder.Commands();
    if (discardBatch != batch) {
        recorder.OnDiscard([this] {
            std::lock_guard discardLock(mutex);
            republish = true;
            preparedBatch.store(0u, std::memory_order_release);
        });
        discardBatch = batch;
    }
    recordTableBarrier(commands, true);
    if (assign && !rebuilt && used != nullptr && frame >= usedCopyFrame + UsedReadFrames) {
        auto readback = std::make_shared<Graphics::Buffer>(context, used->Size(), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const VkBufferCopy region{0, 0, used->Size()};
        context.Resolved(&Graphics::DeviceFunctions::cmdCopyBuffer, "vkCmdCopyBuffer")(commands, used->Handle(), readback->Handle(), 1, &region);
        recorder.OnComplete([shared = rings, readback, layout = keys.Layout()] { readUsed(shared, readback, layout); });
        recorder.OweHostRead();
        usedCopyFrame = frame;
    }
    if (clear || discarded || ring == nullptr) {
        context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, seen->Handle(), 0, VK_WHOLE_SIZE, 0u);
        ++counts.seenClears;
    }
    const auto words = keys.Words();
    const auto bytes = words.size() * sizeof(std::uint32_t);
    if (grown || (mapped && rebuilt)) {
        if (table != nullptr) recorder.Keep(table);
        table = tableBuffer(bytes);
        tableBuckets = keys.Buckets();
    }
    if (grown) {
        if (used != nullptr) recorder.Keep(used);
        used = std::make_shared<Graphics::Buffer>(context, static_cast<std::size_t>(keys.Buckets()) * sizeof(std::uint32_t), DeviceUsage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (rebuilt) {
        context.Resolved(&Graphics::DeviceFunctions::cmdFillBuffer, "vkCmdFillBuffer")(commands, used->Handle(), 0, VK_WHOLE_SIZE, 0u);
        if (mapped) {
            std::memcpy(table->Bytes().data(), words.data(), bytes);
        } else {
            auto staging = std::make_shared<Graphics::Buffer>(context, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            std::memcpy(staging->Bytes().data(), words.data(), bytes);
            const VkBufferCopy region{0, 0, bytes};
            context.Resolved(&Graphics::DeviceFunctions::cmdCopyBuffer, "vkCmdCopyBuffer")(commands, staging->Handle(), table->Handle(), 1, &region);
            recorder.Keep(std::move(staging));
        }
        tableLayout = keys.Layout();
        ++counts.uploads;
    } else {
        for (std::size_t first = 0; first < changed.size();) {
            auto last = first;
            while (last + 1u < changed.size() && changed[last + 1u] == changed[last] + 1u && (last + 2u - first) * Abi::BucketBytes <= UpdateBufferBytes) ++last;
            const auto offset = static_cast<VkDeviceSize>(changed[first]) * Abi::BucketBytes;
            context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, table->Handle(), offset, static_cast<VkDeviceSize>(last + 1u - first) * Abi::BucketBytes, words.data() + static_cast<std::size_t>(changed[first]) * Abi::BucketWords);
            counts.bucketUpdates += last + 1u - first;
            first = last + 1u;
        }
    }
    if (assign || grown || (mapped && rebuilt) || publishUsed != usedPublished) {
        if (assign) {
            static_cast<void>(assignRing(recorder, batch, frame));
        }
        std::array<std::uint32_t, Abi::HeaderWords> fields{};
        const auto tableAddress = table->DeviceAddress();
        const auto ringAddress = ring->DeviceAddress();
        const auto seenAddress = seen->DeviceAddress();
        const auto usedAddress = publishUsed ? used->DeviceAddress() : std::uint64_t{0};
        usedPublished = publishUsed;
        fields[Abi::HeaderVersion] = Abi::Version;
        fields[Abi::HeaderTableLow] = static_cast<std::uint32_t>(tableAddress);
        fields[Abi::HeaderTableHigh] = static_cast<std::uint32_t>(tableAddress >> 32u);
        fields[Abi::HeaderMask] = keys.Buckets() - 1u;
        fields[Abi::HeaderRingLow] = static_cast<std::uint32_t>(ringAddress);
        fields[Abi::HeaderRingHigh] = static_cast<std::uint32_t>(ringAddress >> 32u);
        fields[Abi::HeaderRingCapacity] = ringCapacity;
        fields[Abi::HeaderSeenLow] = static_cast<std::uint32_t>(seenAddress);
        fields[Abi::HeaderSeenHigh] = static_cast<std::uint32_t>(seenAddress >> 32u);
        fields[Abi::HeaderSeenSlots] = seenSlots;
        fields[Abi::HeaderUsedLow] = static_cast<std::uint32_t>(usedAddress);
        fields[Abi::HeaderUsedHigh] = static_cast<std::uint32_t>(usedAddress >> 32u);
        fields[Abi::HeaderFrameStamp] = Abi::FrameStamp(frame);
        if (mapped && !headerReady) {
            writeHeader(0u, fields);
            headerReady = true;
        } else {
            context.Resolved(&Graphics::DeviceFunctions::cmdUpdateBuffer, "vkCmdUpdateBuffer")(commands, header->Handle(), 0, sizeof(fields), fields.data());
        }
    }
    recorder.Keep(table);
    recorder.Keep(ring);
    recorder.Keep(used);
    recordTableBarrier(commands, false);
    return true;
}

void DeviceTable::drain(const std::shared_ptr<Rings>& rings, const std::shared_ptr<Graphics::Buffer>& drained) {
    drained->Invalidate();
    const auto bytes = drained->Bytes();
    const auto decoded = Graphics::DecodeDeviceImageRing(std::span<const std::uint32_t>(reinterpret_cast<const std::uint32_t*>(bytes.data()), ringWords(rings->capacity)), rings->capacity);
    std::lock_guard lock(rings->mutex);
    ++rings->drained;
    if (decoded.dropped != 0u) rings->clearSeen = true;
    rings->written += decoded.written;
    rings->dropped += decoded.dropped;
    rings->misses.insert(rings->misses.end(), decoded.misses.begin(), decoded.misses.end());
    if (!rings->misses.empty() || rings->clearSeen) rings->pending.store(true, std::memory_order_release);
    rings->free.push_back(drained);
}

void DeviceTable::readUsed(const std::shared_ptr<Rings>& rings, const std::shared_ptr<Graphics::Buffer>& readback, std::uint64_t layout) {
    readback->Invalidate();
    const auto bytes = readback->Bytes();
    std::vector<std::uint32_t> stamps(bytes.size() / sizeof(std::uint32_t));
    std::memcpy(stamps.data(), bytes.data(), stamps.size() * sizeof(std::uint32_t));
    std::lock_guard lock(rings->mutex);
    rings->used = std::move(stamps);
    rings->usedLayout = layout;
    rings->usedReady = true;
    rings->pending.store(true, std::memory_order_release);
}

Counts DeviceTable::Totals() const {
    std::lock_guard lock(mutex);
    auto counts = directory.Totals();
    {
        std::lock_guard ringLock(rings->mutex);
        counts.drains = rings->drained;
        counts.dropped = rings->dropped;
    }
    counts.misses = missesSeen.load(std::memory_order_relaxed);
    counts.served = served.load(std::memory_order_relaxed);
    counts.readLists = readLists.load(std::memory_order_relaxed);
    counts.plans = plans.load(std::memory_order_relaxed);
    counts.primerWords = SharedPrimer().End();
    counts.forming = FormCounts();
    counts.live = directory.Live();
    counts.dead = directory.Dead();
    counts.pending = directory.Pending();
    return counts;
}

bool Directory::OverlapsLive(std::uint64_t begin, std::uint64_t end) const {
    if (end <= begin) return false;
    if (unboundedLiveCount != 0u) return true;
    if (largeLiveSpans.empty() && liveBuckets.empty()) return false;
    for (const auto& span : largeLiveSpans) {
        if (begin < span.end && span.begin < end) return true;
    }
    if (liveBuckets.empty()) return false;
    const std::uint64_t firstBucket = begin >> LiveBucketShift;
    const std::uint64_t lastBucket = (end - 1u) >> LiveBucketShift;
    if (lastBucket - firstBucket <= liveBuckets.size()) {
        for (std::uint64_t bucket = firstBucket; bucket <= lastBucket; ++bucket) {
            const auto found = liveBuckets.find(bucket);
            if (found == liveBuckets.end()) continue;
            for (const auto& span : found->second) {
                if (begin < span.end && span.begin < end) return true;
            }
        }
    } else {
        for (const auto& [bucket, spans] : liveBuckets) {
            if (bucket < firstBucket || bucket > lastBucket) continue;
            for (const auto& span : spans) {
                if (begin < span.end && span.begin < end) return true;
            }
        }
    }
    return false;
}

void Directory::CopyLiveSpans(std::vector<std::pair<std::uint64_t, std::uint64_t>>& out, bool& unbounded) const {
    out.clear();
    unbounded = false;
    if (entries.empty()) return;
    if (unboundedLiveCount != 0u) {
        unbounded = true;
        return;
    }
    out.reserve(entries.size());
    for (const auto& [key, entry] : entries) {
        if (entry.noBacking) continue;
        if (entry.bound.address == 0u || entry.bound.bytes == 0u) {
            unbounded = true;
            out.clear();
            return;
        }
        out.emplace_back(entry.bound.address, entry.bound.address + entry.bound.bytes);
    }
    std::ranges::sort(out);
    std::size_t write = 0;
    for (const auto& span : out) {
        if (write != 0u && span.first <= out[write - 1u].second) {
            out[write - 1u].second = std::max(out[write - 1u].second, span.second);
            continue;
        }
        out[write++] = span;
    }
    out.resize(write);
}

bool DeviceTable::OverlapsLive(std::uint64_t begin, std::uint64_t end) const {
    if (end <= begin) return false;
    std::shared_lock lock(mutex);
    return directory.OverlapsLive(begin, end);
}

void Install(DeviceTable* table) {
    installed().store(table, std::memory_order_release);
}

DeviceTable* Installed() {
    return installed().load(std::memory_order_acquire);
}

bool CoalesceEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_GPU_IMAGE_COALESCE");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

bool FrameRingEnabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_GPU_IMAGE_FRAME_RING");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
    }();
    return on;
}

std::string CensusLine(std::uint64_t frame) {
    const auto* table = Installed();
    if (table == nullptr) return {};
    static std::mutex mutex;
    static Counts last;
    static std::uint64_t lastFrame = 0;
    std::lock_guard lock(mutex);
    const auto now = table->Totals();
    const auto frames = frame > lastFrame ? frame - lastFrame : 1u;
    const auto delta = [](std::uint64_t value, std::uint64_t before) { return static_cast<unsigned long long>(value >= before ? value - before : value); };
    char text[1536];
    std::snprintf(text, sizeof(text), "[recode-gpu-images] frame %llu: %llu stages served, %llu inserts, %llu updates, %llu refreshed in place, %llu retires (%llu re-inserted), %llu refused, %llu unbound, %llu without a record, %llu full, %llu evicted (unused %llu, pressure %llu), %llu dead in place (%llu revived, %llu compactions), %llu rechecked after record changes, used stamps read %llu (%llu readbacks, %llu stale), %llu slots live, %llu held to completion, %.1f misses a frame (%llu dropped; %llu bound by then, %llu after record changes, %llu new or evicted), %llu reads of cleared depth left at zero, %llu ring drains, %llu primed of %llu T#s (%llu skipped above half the cap), %llu publications (%llu uploads, %llu buckets, %llu seen clears, %llu pass breaks), eligible for read lists %llu, plans %llu",
        static_cast<unsigned long long>(frame), delta(now.served, last.served), delta(now.inserts, last.inserts), delta(now.updates, last.updates), delta(now.refreshes, last.refreshes), delta(now.retires, last.retires), delta(now.reinserts, last.reinserts), delta(now.refusals, last.refusals), delta(now.unbound, last.unbound), delta(now.unheld, last.unheld), delta(now.full, last.full), delta(now.evictedUnused + now.evictedPressure, last.evictedUnused + last.evictedPressure), delta(now.evictedUnused, last.evictedUnused), delta(now.evictedPressure, last.evictedPressure), static_cast<unsigned long long>(now.dead), delta(now.revived, last.revived), delta(now.compactions, last.compactions), delta(now.rechecked, last.rechecked), delta(now.stampsRead, last.stampsRead), delta(now.usedReads, last.usedReads), delta(now.staleReads, last.staleReads), static_cast<unsigned long long>(now.live), static_cast<unsigned long long>(now.pending), static_cast<double>(delta(now.misses, last.misses)) / static_cast<double>(frames), delta(now.dropped, last.dropped), delta(now.missesLive, last.missesLive), delta(now.missesChanged, last.missesChanged), delta(now.missesOther, last.missesOther), delta(now.clearedDepths, last.clearedDepths), delta(now.drains, last.drains), delta(now.primed, last.primed), static_cast<unsigned long long>(now.primerWords), delta(now.primeSkips, last.primeSkips), delta(now.publications, last.publications), delta(now.uploads, last.uploads), delta(now.bucketUpdates, last.bucketUpdates), delta(now.seenClears, last.seenClears), delta(now.passBreaks, last.passBreaks), delta(now.readLists, last.readLists), delta(now.plans, last.plans));
    std::string line = text;
    const auto cause = [&](PassCause which) { return delta(now.passBreakCauses[static_cast<std::size_t>(which)], last.passBreakCauses[static_cast<std::size_t>(which)]); };
    const auto skipped = [&](TableSkip which) { return delta(now.forming.skipped[static_cast<std::size_t>(which)], last.forming.skipped[static_cast<std::size_t>(which)]); };
    std::snprintf(text, sizeof(text), "; keys in stream order %llu checked (%llu current, %llu sets current as a whole, %llu prepare fast, %llu refreshed in place, %llu rebound to a new slot, %llu inserted, %llu unbound, %llu full, %llu record bytes refreshed), %llu key sets formed (%llu from the memo), tables read %llu (%llu keys), tables skipped: GPU-written %llu, too large %llu, shape %llu, unreadable %llu, table samplers %llu; %llu buckets written through the mapping, %llu miss ring switches in the stream (earlier batches in flight), %llu checks deferred while a pass is open; pass breaks by cause: insert %llu, batch %llu, rebuild %llu, slot change %llu, check %llu, evict %llu, miss %llu, seen clear %llu, readback %llu; misses after record changes %llu, after evictions %llu, new %llu; %llu images first written by the GPU, %llu of their keys bound before a shader read them",
        delta(now.keysChecked, last.keysChecked), delta(now.keysCurrent, last.keysCurrent), delta(now.setsCurrent, last.setsCurrent), delta(now.prepareFast, last.prepareFast), delta(now.keysRefreshed, last.keysRefreshed), delta(now.keysRebound, last.keysRebound), delta(now.keysInserted, last.keysInserted), delta(now.keysUnbound, last.keysUnbound), delta(now.keysFull, last.keysFull), delta(now.bytesRefreshed, last.bytesRefreshed), delta(now.forming.sets, last.forming.sets), delta(now.forming.memoHits, last.forming.memoHits), delta(now.forming.tables, last.forming.tables), delta(now.forming.keys, last.forming.keys), skipped(TableSkip::GpuWritten), skipped(TableSkip::TooLarge), skipped(TableSkip::Shape), skipped(TableSkip::Unreadable), skipped(TableSkip::TableSampler), delta(now.directBuckets, last.directBuckets), delta(now.streamedRings, last.streamedRings), delta(now.deferred, last.deferred), cause(PassCause::Insert), cause(PassCause::Batch), cause(PassCause::Rebuild), cause(PassCause::SlotChange), cause(PassCause::Check), cause(PassCause::Evict), cause(PassCause::Miss), cause(PassCause::Clear), cause(PassCause::Readback), delta(now.missesChanged, last.missesChanged), delta(now.missesEvicted, last.missesEvicted), delta(now.missesOther, last.missesOther), delta(now.imagesReady, last.imagesReady), delta(now.readyKeys, last.readyKeys));
    line += text;
    last = now;
    lastFrame = frame;
    return line;
}

void MaybeReport() {
    using Clock = std::chrono::steady_clock;
    static std::atomic<std::int64_t> next{0};
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(Clock::now().time_since_epoch()).count();
    auto due = next.load(std::memory_order_relaxed);
    if (due == 0) {
        next.compare_exchange_strong(due, now + 10);
        return;
    }
    if (now < due || !next.compare_exchange_strong(due, now + 10)) return;
    const auto line = CensusLine(ResidencyService::Get().Frame());
    if (!line.empty()) std::fprintf(stderr, "%s\n", line.c_str());
}

}
