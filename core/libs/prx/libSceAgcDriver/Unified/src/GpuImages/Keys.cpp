#include "prx/libSceAgcDriver/Unified/src/GpuImages/Shared.hpp"

namespace AgcDriver::Unified::GpuImages {

namespace {

using Materializer = ShaderRecompiler::ResourceMaterializer;

constexpr std::uint64_t GuestPageBytes = 4096u;
constexpr std::uint32_t ReductionBits = 3u << 29u;
constexpr std::uint64_t DomainPositions = 256u;

constexpr std::uint64_t AddressMask = 0xffffffffffffull;
constexpr std::uint32_t MetadataWord = 6u;
constexpr std::uint32_t MetadataLowShift = 24u;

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

}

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
    static const Settings settings = ParseSettings(nullptr, nullptr, nullptr, nullptr);
    return settings;
}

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

namespace {

bool integerTextureFormat(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT:
        case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_B8G8R8A8_UINT: case VK_FORMAT_B8G8R8A8_SINT:
        case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2B10G10R10_SINT_PACK32:
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT:
        case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT:
        case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT:
        case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT:
            return true;
        default: return false;
    }
}

bool fourComponentTextureFormat(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_USCALED: case VK_FORMAT_R8G8B8A8_SSCALED: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_SNORM_PACK32: case VK_FORMAT_A2B10G10R10_USCALED_PACK32: case VK_FORMAT_A2B10G10R10_SSCALED_PACK32: case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2B10G10R10_SINT_PACK32:
        case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_USCALED: case VK_FORMAT_R16G16B16A16_SSCALED: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_SFLOAT:
        case VK_FORMAT_A1R5G5B5_UNORM_PACK16: case VK_FORMAT_R5G5B5A1_UNORM_PACK16: case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK: case VK_FORMAT_BC7_UNORM_BLOCK: case VK_FORMAT_BC7_SRGB_BLOCK:
            return true;
        default: return false;
    }
}

bool keepsOpaqueWhite(const ShaderRecompiler::ImageResource& mode, const Graphics::GuestTextureResource& resource, VkFormat format) {
    const auto component = [](std::uint8_t dstSel) { return dstSel >= 4u && dstSel <= 7u; };
    const bool native = mode.conversionFormat == ShaderRecompiler::IrBufferFormat::Invalid && mode.packedFormat == ShaderRecompiler::IrBufferFormat::Invalid && !mode.depthBits;
    return native && fourComponentTextureFormat(format) && component(resource.dstSelX) && component(resource.dstSelY) && component(resource.dstSelZ) && component(resource.dstSelW);
}

}

bool RequestsFor(const Key& key, KeyRequests& out, std::string& refusal) {
    out = {};
    const auto samplerClass = key[Abi::SamplerClassWord];
    if (samplerClass == Bindless::TableSamplerKeyClass) {
        namespace Variant = Bindless::SamplerVariant;
        const auto variant = key[Bindless::SamplerVariantWord];
        std::array<std::uint32_t, Abi::SamplerWords> words{};
        std::copy_n(key.begin() + Abi::SamplerWord, Abi::SamplerWords, words.begin());
        if (Graphics::BorderColorTableIndex(words).has_value()) {
            refusal = "border color table sampler";
            return false;
        }
        if ((variant & Variant::PointFilter) != 0u) words[2] = Heap::PointFilterWord(words[2]);
        if ((words[0] & (1u << 15u)) != 0u) {
            refusal = "unnormalized table sampler";
            return false;
        }
        if (const auto reduction = (words[0] >> 29u) & 3u; reduction == 1u || reduction == 2u) {
            refusal = "reducing table sampler";
            return false;
        }
        const std::array<std::uint32_t, 3> clamps{words[0] & 7u, (words[0] >> 3u) & 7u, (words[0] >> 6u) & 7u};
        if (std::ranges::any_of(clamps, [](std::uint32_t clamp) { return clamp == 4u || clamp == 5u || clamp == 7u; })) {
            refusal = "unsupported border clamp table sampler";
            return false;
        }
        const bool border = std::ranges::find(clamps, 6u) != clamps.end();
        if (border && (words[3] >> 30u) == 2u && (variant & Variant::OpaqueWhite) == 0u) {
            refusal = "opaque white border table sampler";
            return false;
        }
        if (border && (variant & Variant::NumericMismatch) != 0u) {
            refusal = "numeric mismatch border table sampler";
            return false;
        }
        if (Graphics::SingleLevelSamplerWords(words, true, false).has_value()) {
            refusal = "aniso override table sampler";
            return false;
        }
        const bool integerBorder = border && (variant & Variant::IntegerView) != 0u;
        try {
            const auto descriptor = Graphics::DecodeSamplerResource(words, false, false, integerBorder);
            if (Graphics::Sampler::ReadsOpaqueBlackBorder(descriptor)) {
                refusal = "opaque black border table sampler";
                return false;
            }
            if (Graphics::Sampler::ShaderAppliesLodBias(descriptor)) {
                refusal = "lod bias table sampler";
                return false;
            }
            if (descriptor.disableDegamma && (variant & Variant::Srgb) != 0u) {
                refusal = "disable degamma srgb table sampler";
                return false;
            }
        } catch (const std::exception& error) {
            refusal = error.what();
            return false;
        }
        out.samplerOnly = true;
        out.sampled = true;
        out.sampler.kind = Heap::SamplerKind;
        out.sampler.flags = Heap::RequestFlag::Sampler | Heap::RequestFlag::TableSampler;
        if ((variant & Variant::Compare) != 0u) out.sampler.flags |= Heap::RequestFlag::Compare;
        if ((variant & Variant::PointFilter) != 0u) out.sampler.flags |= Heap::RequestFlag::Point;
        if (integerBorder) out.sampler.flags |= Heap::RequestFlag::IntegerBorder;
        std::copy_n(words.begin(), Abi::SamplerWords, out.sampler.words.begin());
        return true;
    }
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
        if (samplerClass == Bindless::TableImageKeyClass) out.samplerVariant = Bindless::SamplerVariant::NoSampler;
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
    if (found->image.depthCompare) Heap::PromoteCompareLineWords(out.image.words);
    if (mode.conversionFormat != ShaderRecompiler::IrBufferFormat::Invalid || mode.depthBits) out.image.words[3] = (out.image.words[3] & ~0xfffu) | ShaderRecompiler::ShaderImageIdentitySwizzle;
    if (Heap::NullImageWords(out.image.words)) out.image.flags = Heap::RequestFlag::Inactive;
    if (samplerClass == Bindless::NoSamplerClass) return true;
    if (samplerClass == Bindless::TableImageKeyClass) {
        namespace Variant = Bindless::SamplerVariant;
        std::uint32_t variant = 0u;
        if (mode.depthCompare) variant |= Variant::Compare;
        if (Materializer::RequiresPointSampler(mode)) variant |= Variant::PointFilter;
        if ((out.image.flags & Heap::RequestFlag::Inactive) == 0u) {
            try {
                const auto resource = Graphics::DecodeTextureResource(out.image.words);
                const auto format = Graphics::ResolveTextureFormat(resource.format);
                const bool integerImage = mode.numericClass == ShaderRecompiler::IrTextureNumericClass::Uint || mode.numericClass == ShaderRecompiler::IrTextureNumericClass::Sint;
                const bool integerView = mode.conversionFormat == ShaderRecompiler::IrBufferFormat::Invalid && !mode.depthBits && integerTextureFormat(format);
                if (integerView) variant |= Variant::IntegerView;
                if (integerView != integerImage) variant |= Variant::NumericMismatch;
                if (keepsOpaqueWhite(mode, resource, format)) variant |= Variant::OpaqueWhite;
                if (Graphics::IsSrgbTextureFormat(resource.format)) variant |= Variant::Srgb;
            } catch (const std::exception& error) {
                refusal = error.what();
                return false;
            }
        }
        out.samplerVariant = variant;
        return true;
    }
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
        const auto latest = Events::Shared().Serial();
        const auto serial = Events::Shared().SettledSerial();
        {
            std::lock_guard lock(memos.mutex);
            if (const auto found = memos.entries.find(hash); found != memos.entries.end() && found->second.signature == signature && memoCurrent(found->second, latest)) {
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

}
