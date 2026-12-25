#include "prx/libSceAgcDriver/Unified/include/InterfaceHistory.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/Programs.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "CacheKey.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "ShaderCacheDirectory.hpp"
#include "ShaderDiskCache.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <type_traits>

namespace AgcDriver::Unified::InterfaceHistory {

namespace {

struct FileHeader {
    std::uint32_t magic = 0x48494341u;
    std::uint32_t version = 1u;
    std::uint32_t recordBytes = sizeof(Record);
    std::uint32_t pixelBytes = PixelPrefixBytes;

    bool operator==(const FileHeader&) const = default;
};

static_assert(std::is_trivially_copyable_v<Record> && std::has_unique_object_representations_v<Record>);

std::uint64_t checkOf(const Record& record) {
    return ShaderRecompiler::HashBytes(std::as_bytes(std::span(&record, 1)).first(offsetof(Record, check)));
}

bool writeWhole(const std::filesystem::path& file, std::span<const std::byte> bytes, std::ios::openmode mode) {
    std::ofstream out(file, std::ios::binary | mode);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.flush();
    return static_cast<bool>(out);
}

bool enabled() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_RECODE_INTERFACE_HISTORY");
        return (value == nullptr || std::strcmp(value, "0") != 0) && ShaderRecompiler::ShaderDiskCache::Enabled();
    }();
    return on;
}

struct Service {
    struct Waiting {
        std::shared_ptr<const DriverDetail::ShaderSnapshot> snapshot;
        std::weak_ptr<VulkanDevice> device;
        Record record;
    };

    Service() : history([] {
        auto directory = ShaderRecompiler::ShaderDiskCache::EntryDirectory();
#ifdef _WIN32
        std::error_code error;
        const auto native = ShaderRecompiler::NativeCachePath_nid_no_patch(directory, error);
        if (!error) directory = native;
#endif
        return directory / "interfaces.history";
    }()) {}

    static Service& Get() {
        static auto* service = new Service();
        return *service;
    }

    void Submit(Waiting waiting) {
        DriverDetail::SubmitBackgroundPreparation([this, waiting = std::move(waiting)] { preload(waiting); });
    }

    History history;
    std::mutex mutex;
    bool started = false;
    std::vector<Waiting> waiting;
    std::unordered_set<std::uint64_t> used;
    std::unordered_set<std::uint64_t> loaded;
    std::uint64_t unusedWords = 0;
    std::uint64_t preloads = 0;
    std::uint64_t served = 0;
    std::uint64_t late = 0;
    std::uint64_t skipped = 0;
    std::uint64_t failed = 0;
    std::uint64_t nanoseconds = 0;

private:
    void preload(const Waiting& entry) {
        const auto device = entry.device.lock();
        if (device == nullptr) return;
        const auto identity = Identity(entry.record);
        {
            std::lock_guard lock(mutex);
            if (used.contains(identity) || loaded.contains(identity)) return;
            if (unusedWords + entry.record.codeWords > UnusedWordLimit) {
                ++skipped;
                return;
            }
        }
        const auto started = std::chrono::steady_clock::now();
        const auto& snapshot = *entry.snapshot;
        const auto address = snapshot.codeAddress + entry.record.codeOffset * sizeof(std::uint32_t);
        const std::vector<std::uint32_t> userData(entry.record.userDataCount);
        const std::array<ShaderRecompiler::MemoryRegion, 2> memory{{{snapshot.codeAddress, std::as_bytes(std::span(snapshot.code))}, {snapshot.headerAddress, snapshot.header}}};
        bool prepared = false;
        try {
            auto request = Rebuild(entry.record, {ShaderRecompiler::ShaderStage::Fragment, address, std::span(snapshot.code).subspan(entry.record.codeOffset), snapshot.headerAddress, snapshot.header}, userData, Resolve::HeapTarget(device->Target()));
            if (request.has_value()) {
                const std::span<const ShaderRecompiler::MemoryRegion> regions(memory.data(), snapshot.header.empty() ? 1u : 2u);
                request->context.memory = regions;
                GpuImages::Apply(*request, address);
                prepared = ShaderRecompiler::PrepareShader(*request) != nullptr;
            }
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[recode-interface-history] shader 0x%llx is left for its first draw: %.200s\n", static_cast<unsigned long long>(address), error.what());
        }
        std::lock_guard lock(mutex);
        nanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        if (!prepared) {
            ++failed;
            return;
        }
        ++preloads;
        if (used.contains(identity) || !loaded.insert(identity).second) return;
        unusedWords += entry.record.codeWords;
    }
};

}

std::uint64_t CodeHash(std::span<const std::uint32_t> code) {
    return ShaderRecompiler::HashBytes(std::as_bytes(code));
}

std::optional<Record> Describe(const ShaderRecompiler::RecompileRequest& request, std::uint64_t code, std::size_t codeWords, std::size_t codeOffset) {
    const auto& context = request.context;
    if (request.shader.stage != ShaderRecompiler::ShaderStage::Fragment || !request.useCache || !context.pixel.has_value() || !context.pixel->targetMerges.empty()) return std::nullopt;
    if (context.compute.has_value() || context.vertex.has_value() || !context.linkedCallFallbacks.empty() || !context.splitState.empty()) return std::nullopt;
    if (request.graphics.has_value() && (request.graphics->mesh.has_value() || request.graphics->emulateBarycentrics)) return std::nullopt;
    Record record;
    std::memset(&record, 0, sizeof(record));
    record.code = code;
    record.context = ShaderRecompiler::RecompileCacheKey::ContextHash(request);
    record.codeWords = static_cast<std::uint32_t>(codeWords);
    record.codeOffset = static_cast<std::uint32_t>(codeOffset);
    record.waveSize = context.waveSize;
    record.userDataBase = context.userDataBaseRegister;
    record.userDataCount = static_cast<std::uint32_t>(context.userData.size());
    if (context.floatMode.has_value()) {
        const auto& mode = *context.floatMode;
        record.hasFloatMode = 1u;
        record.floatMode = mode.floatMode;
        record.floatFlags = (mode.dx10Clamp ? 1u : 0u) | (mode.ieeeMode ? 2u : 0u) | (mode.fp16Overflow ? 4u : 0u);
    }
    record.sampleFlags = (context.convertedSamples ? 1u : 0u) | (context.layerRowSamples ? 2u : 0u);
    record.layout = {request.layout.descriptorSet, request.layout.firstBinding, request.layout.pushConstantOffsetBytes, request.layout.pushConstantSizeBytes};
    record.sampleOrder = context.pixel->sampleOrder;
    std::memcpy(record.pixel.data(), reinterpret_cast<const std::byte*>(&*context.pixel), record.pixel.size());
    record.check = checkOf(record);
    return record;
}

std::optional<ShaderRecompiler::RecompileRequest> Rebuild(const Record& record, const ShaderRecompiler::ShaderBinary& shader, std::span<const std::uint32_t> userData, const ShaderRecompiler::SpirvTarget& target) {
    if (record.check != checkOf(record) || record.userDataCount != userData.size() || shader.stage != ShaderRecompiler::ShaderStage::Fragment) return std::nullopt;
    ShaderRecompiler::ShaderPixelStageInfo pixel{};
    std::memcpy(reinterpret_cast<std::byte*>(&pixel), record.pixel.data(), record.pixel.size());
    pixel.sampleOrder = record.sampleOrder;
    std::optional<ShaderRecompiler::ShaderFloatMode> mode;
    if (record.hasFloatMode != 0u) mode = ShaderRecompiler::ShaderFloatMode{record.floatMode, (record.floatFlags & 1u) != 0u, (record.floatFlags & 2u) != 0u, (record.floatFlags & 4u) != 0u};
    ShaderRecompiler::RecompileRequest request{
        shader,
        {record.waveSize, record.userDataBase, userData, std::nullopt, std::move(pixel), std::nullopt, {}, mode},
        target,
        {record.layout[0], record.layout[1], record.layout[2], record.layout[3]},
    };
    request.context.convertedSamples = (record.sampleFlags & 1u) != 0u;
    request.context.layerRowSamples = (record.sampleFlags & 2u) != 0u;
    if (ShaderRecompiler::RecompileCacheKey::ContextHash(request) != record.context) return std::nullopt;
    return request;
}

std::uint64_t Identity(const Record& record) {
    std::array<std::uint64_t, 5> words{record.code, record.context, (static_cast<std::uint64_t>(record.codeWords) << 32u) | record.codeOffset};
    words[3] = (static_cast<std::uint64_t>(record.layout[0]) << 32u) | record.layout[1];
    words[4] = (static_cast<std::uint64_t>(record.layout[2]) << 32u) | record.layout[3];
    return ShaderRecompiler::HashBytes(std::as_bytes(std::span(words)));
}

History::History(std::filesystem::path path) : file(std::move(path)) {
    load();
}

void History::load() {
    std::error_code error;
    const auto size = std::filesystem::file_size(file, error);
    std::uint64_t valid = 0;
    if (!error) {
        std::ifstream in(file, std::ios::binary);
        FileHeader header{};
        if (in.read(reinterpret_cast<char*>(&header), sizeof(header)) && header == FileHeader{}) {
            valid = sizeof(header);
            Record record;
            while (in.read(reinterpret_cast<char*>(&record), sizeof(record)) && record.check == checkOf(record)) {
                valid += sizeof(record);
                static_cast<void>(insert(record));
            }
        }
    }
    if (valid == 0u) {
        const FileHeader header;
        static_cast<void>(writeWhole(file, std::as_bytes(std::span(&header, 1)), std::ios::trunc));
    } else if (valid != size) {
        std::filesystem::resize_file(file, valid, error);
    }
}

bool History::insert(const Record& record) {
    if (known.size() >= RecordLimit || !known.insert(Identity(record)).second) return false;
    records[record.code].push_back(record);
    return true;
}

std::vector<Record> History::Find(std::uint64_t code, std::size_t codeWords) const {
    std::lock_guard lock(mutex);
    const auto found = records.find(code);
    if (found == records.end()) return {};
    auto matching = found->second;
    std::erase_if(matching, [&](const Record& record) { return record.codeWords != codeWords || record.codeOffset >= codeWords; });
    return matching;
}

bool History::Add(const Record& record) {
    std::lock_guard lock(mutex);
    return insert(record) && writeWhole(file, std::as_bytes(std::span(&record, 1)), std::ios::app);
}

std::size_t History::Size() const {
    std::lock_guard lock(mutex);
    return known.size();
}

void Registered(const std::shared_ptr<const DriverDetail::ShaderSnapshot>& snapshot, const std::shared_ptr<VulkanDevice>& device) {
    if (snapshot->type != 1 || snapshot->code.size() < MinimumCodeWords || !enabled()) return;
    auto& service = Service::Get();
    for (const auto& record : service.history.Find(CodeHash(snapshot->code), snapshot->code.size())) {
        Service::Waiting entry{snapshot, device, record};
        {
            std::lock_guard lock(service.mutex);
            if (!service.started) {
                service.waiting.push_back(std::move(entry));
                continue;
            }
        }
        service.Submit(std::move(entry));
    }
}

void NoteUse(const DriverDetail::ShaderSnapshot& snapshot, std::size_t codeOffset, const ShaderRecompiler::RecompileRequest& request) {
    if (!enabled()) return;
    auto& service = Service::Get();
    std::vector<Service::Waiting> waiting;
    {
        std::lock_guard lock(service.mutex);
        service.started = true;
        waiting.swap(service.waiting);
    }
    for (auto& entry : waiting) service.Submit(std::move(entry));
    if (request.shader.stage != ShaderRecompiler::ShaderStage::Fragment || snapshot.code.size() < MinimumCodeWords) return;
    const auto record = Describe(request, CodeHash(snapshot.code), snapshot.code.size(), codeOffset);
    if (!record.has_value()) return;
    const auto identity = Identity(*record);
    {
        std::lock_guard lock(service.mutex);
        if (!service.used.insert(identity).second) return;
        if (service.loaded.contains(identity)) {
            ++service.served;
            service.unusedWords -= record->codeWords;
            return;
        }
        ++service.late;
    }
    DriverDetail::SubmitBackgroundPreparation([&service, record = *record] { static_cast<void>(service.history.Add(record)); });
}

std::string Line() {
    if (!enabled()) return {};
    auto& service = Service::Get();
    const auto known = service.history.Size();
    std::lock_guard lock(service.mutex);
    char text[256];
    std::snprintf(text, sizeof(text), "[recode-interface-history] %zu known; %llu loaded ahead in %.0f ms, %llu used by a draw, %llu draws before their load, %llu over the limit, %llu failed\n", known, static_cast<unsigned long long>(service.preloads), static_cast<double>(service.nanoseconds) / 1e6, static_cast<unsigned long long>(service.served), static_cast<unsigned long long>(service.late), static_cast<unsigned long long>(service.skipped), static_cast<unsigned long long>(service.failed));
    return text;
}

}
