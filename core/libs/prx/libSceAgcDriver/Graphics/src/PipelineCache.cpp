#include "prx/libSceAgcDriver/Graphics/include/PipelineCache.hpp"
#include "prx/libSceAgcDriver/Graphics/src/CacheFileLock.hpp"
#include "prx/libc/include/HostThread.hpp"
#include "ShaderCacheDirectory.hpp"
#include "ShaderDiskCache.hpp"
#include "prx/libSceAgcDriver/Graphics/src/MappedCacheFile.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <zstd.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace AgcDriver::Graphics {

namespace {

constexpr std::uint32_t FileMagic = 0x50565041u;
constexpr std::uint32_t FileFormat = 1;

struct VulkanHeader {
    std::uint32_t headerSize;
    std::uint32_t headerVersion;
    std::uint32_t vendorID;
    std::uint32_t deviceID;
    std::uint8_t uuid[VK_UUID_SIZE];
};
static_assert(sizeof(VulkanHeader) == 32);

const char* payloadProblem(std::span<const std::byte> data, const VkPhysicalDeviceProperties& properties) {
    VulkanHeader vulkan{};
    if (data.size() < sizeof(vulkan)) return "no Vulkan header";
    std::memcpy(&vulkan, data.data(), sizeof(vulkan));
    if (vulkan.headerSize < sizeof(vulkan) || vulkan.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || vulkan.vendorID != properties.vendorID || vulkan.deviceID != properties.deviceID || std::memcmp(vulkan.uuid, properties.pipelineCacheUUID, VK_UUID_SIZE) != 0) return "made for another device or driver";
    return nullptr;
}

bool profiling() {
    static const bool profile = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    return profile;
}

constexpr std::size_t CheckedSaveBytes = std::size_t{64} << 20u;
constexpr std::uint64_t LargestDefaultReserveBytes = std::uint64_t{4096} << 20u;

std::atomic<std::uint64_t> mappedSaves{0};
std::atomic<std::uint64_t> mappedWindows{0};
std::atomic<std::uint64_t> postponedSaves{0};
std::atomic<std::uint64_t> loadedTotal{0};

bool switchedOn(const char* value) {
    return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
}

struct HostMemory {
    std::uint64_t available = 0;
    std::uint64_t installed = 0;
};

HostMemory hostMemory() {
#ifdef _WIN32
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status)) return {status.ullAvailPhys, status.ullTotalPhys};
#endif
    return {};
}

std::optional<std::uint64_t> setting(const char* name, const char* text, unsigned shift, unsigned index) {
    if (text == nullptr || *text == '\0') return std::nullopt;
    const auto value = PipelineCache::ParseSetting(text, shift);
    static std::atomic<std::uint32_t> reported{0};
    if (!value.has_value() && (reported.fetch_or(1u << index, std::memory_order_relaxed) & (1u << index)) == 0) std::fprintf(stderr, "[pipeline-cache] ignoring %s=%s: not a whole number in range; using the default\n", name, text);
    return value;
}

std::uint64_t saveReserveBytes(const HostMemory& memory) {
    const auto value = setting("APS5_PIPELINE_CACHE_SAVE_FREE_MB", std::getenv("APS5_PIPELINE_CACHE_SAVE_FREE_MB"), 20u, 0u);
    return value.has_value() ? *value : std::min(LargestDefaultReserveBytes, memory.installed / 16u);
}

#ifdef _WIN32
std::optional<std::size_t> mappedSaveFromBytes() {
    const char* text = std::getenv("APS5_PIPELINE_CACHE_MAPPED_SAVE_MB");
    if (text != nullptr && std::strcmp(text, "off") == 0) return std::nullopt;
    return setting("APS5_PIPELINE_CACHE_MAPPED_SAVE_MB", text, 20u, 1u);
}

std::size_t saveWindowBytes() {
    return setting("APS5_PIPELINE_CACHE_SAVE_WINDOW_KIB", std::getenv("APS5_PIPELINE_CACHE_SAVE_WINDOW_KIB"), 10u, 2u).value_or(std::uint64_t{64} << 20u);
}
#endif

std::mutex& pathMutex(const std::filesystem::path& path) {
    struct Registry {
        std::mutex mutex;
        std::map<std::filesystem::path, std::mutex> paths;
    };
    static auto& registry = *new Registry;
    std::lock_guard lock(registry.mutex);
    return registry.paths[path];
}

}

PipelineCache::PipelineCache(const Context& context, const VkPhysicalDeviceProperties& properties, bool loadFromFile) : context(context), properties(properties) {
    static_assert(sizeof(FileHeader) == 24);
    const bool skipLoad = switchedOn(std::getenv("APS5_PIPELINE_CACHE_NO_LOAD"));
    saving = !skipLoad && !switchedOn(std::getenv("APS5_PIPELINE_CACHE_NO_SAVE"));
    const auto directory = ShaderRecompiler::ShaderCacheDirectory();
    if (!directory.empty()) {
        std::string uuid;
        for (const auto byte : properties.pipelineCacheUUID) {
            char digits[3];
            std::snprintf(digits, sizeof(digits), "%02x", static_cast<unsigned>(byte));
            uuid += digits;
        }
        char version[17];
        std::snprintf(version, sizeof(version), "%016llx", static_cast<unsigned long long>(ShaderRecompiler::ShaderDiskCache::SourceVersion()));
        char name[160];
        std::snprintf(name, sizeof(name), "vk-pipelines-%04x-%04x-%08x-%s.bin", properties.vendorID, properties.deviceID, properties.driverVersion, uuid.c_str());
        path = directory / version / name;
    }
    std::vector<std::byte> initialData;
    if (!path.empty()) {
        std::lock_guard pathLock(pathMutex(path));
        if (skipLoad) std::fprintf(stderr, "[pipeline-cache] starting empty without reading or writing %s (APS5_PIPELINE_CACHE_NO_LOAD)\n", path.string().c_str());
        else if (loadFromFile) load(initialData);
        if (!skipLoad && !saving) std::fprintf(stderr, "[pipeline-cache] not saving to %s (APS5_PIPELINE_CACHE_NO_SAVE)\n", path.string().c_str());
    }
    if (!initialData.empty() && StripNvidiaPipelineCacheDict(initialData)) {
        loadedBytes = initialData.size();
        strippedOnLoad = true;
        std::fprintf(stderr, "[pipeline-cache] stripped _NVDICT_ from %s -> %.1f KiB\n", path.string().c_str(), static_cast<double>(initialData.size()) / 1024.0);
    }
    VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    info.initialDataSize = initialData.size();
    info.pInitialData = initialData.empty() ? nullptr : initialData.data();
    const auto create = context.Function<PFN_vkCreatePipelineCache>("vkCreatePipelineCache");
    VkResult result = create(context.device, &info, nullptr, &cache);
    if (result != VK_SUCCESS && !initialData.empty()) {
        std::fprintf(stderr, "[pipeline-cache] the driver refused %s (Vulkan result %d); starting empty\n", path.string().c_str(), static_cast<int>(result));
        info.initialDataSize = 0;
        info.pInitialData = nullptr;
        loadedBytes = 0;
        settledBytes = 0;
        settledFile.reset();
        result = create(context.device, &info, nullptr, &cache);
    }
    Check(result, "vkCreatePipelineCache");
    try {
        if (!path.empty() && saving) saver = Libc::StartHostThread([this] { run(); });
    } catch (...) {
        context.Function<PFN_vkDestroyPipelineCache>("vkDestroyPipelineCache")(context.device, cache, nullptr);
        throw;
    }
}

PipelineCache::~PipelineCache() {
    if (saver.joinable()) {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        wake.notify_all();
        saver.join();
        save(true, true);
    }
    context.Function<PFN_vkDestroyPipelineCache>("vkDestroyPipelineCache")(context.device, cache, nullptr);
}

std::span<const std::byte> PipelineCache::File::Payload() const {
    return std::span(contents).subspan(sizeof(FileHeader));
}

PipelineCache::File PipelineCache::readFile() const {
    File file;
    if (path.empty()) {
        file.state = FileState::Missing;
        return file;
    }
    if (!ShaderRecompiler::ReadWholeFile(path, file.contents)) {
        std::error_code error;
#ifdef _WIN32
        const auto native = ShaderRecompiler::NativeCachePath_nid_no_patch(path, error);
        const bool exists = !error && std::filesystem::exists(native, error);
#else
        const bool exists = std::filesystem::exists(path, error);
#endif
        file.state = exists || error ? FileState::Unreadable : FileState::Missing;
        return file;
    }
    file.state = FileState::Invalid;
    if (file.contents.size() < sizeof(FileHeader)) {
        file.invalidReason = "truncated";
        return file;
    }
    std::memcpy(&file.header, file.contents.data(), sizeof(FileHeader));
    if (file.header.magic != FileMagic || file.header.format != FileFormat) {
        file.invalidReason = "another format";
        return file;
    }
    if (file.header.dataBytes != file.contents.size() - sizeof(FileHeader)) {
        file.invalidReason = "truncated";
        return file;
    }
    const auto data = file.Payload();
    if (ShaderRecompiler::HashBytes(data) != file.header.dataHash) {
        file.invalidReason = "checksum mismatch";
        return file;
    }
    if (const auto problem = payloadProblem(data, properties); problem != nullptr) {
        file.invalidReason = problem;
        return file;
    }
    file.state = FileState::Valid;
    return file;
}

std::optional<PipelineCache::FileHeader> PipelineCache::readHeader() const {
    if (path.empty()) return std::nullopt;
#ifdef _WIN32
    std::error_code error;
    const auto native = ShaderRecompiler::NativeCachePath_nid_no_patch(path, error);
    if (error) return std::nullopt;
    const auto file = CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};
    FileHeader header{};
    DWORD readBytes = 0;
    if (!ReadFile(file, &header, sizeof(header), &readBytes, nullptr) || readBytes != sizeof(header)) return std::nullopt;
#else
    std::ifstream file(path, std::ios::binary);
    FileHeader header{};
    if (!file.read(reinterpret_cast<char*>(&header), sizeof(header))) return std::nullopt;
#endif
    if (header.magic != FileMagic || header.format != FileFormat) return std::nullopt;
    return header;
}

void PipelineCache::load(std::vector<std::byte>& initialData) {
    auto file = readFile();
    if (file.state == FileState::Missing) return;
    if (file.state == FileState::Unreadable) {
        std::fprintf(stderr, "[pipeline-cache] cannot read %s; starting empty\n", path.string().c_str());
        return;
    }
    if (file.state == FileState::Invalid) {
        std::fprintf(stderr, "[pipeline-cache] ignoring %s: %s\n", path.string().c_str(), file.invalidReason);
        return;
    }
    initialData = std::move(file.contents);
    initialData.erase(initialData.begin(), initialData.begin() + sizeof(FileHeader));
    loadedBytes = initialData.size();
    settledBytes = initialData.size();
    settledFile = file.header;
    holdsFile = true;
    loadedTotal.fetch_add(initialData.size(), std::memory_order_relaxed);
    std::fprintf(stderr, "[pipeline-cache] loaded %.1f KiB from %s\n", static_cast<double>(initialData.size()) / 1024.0, path.string().c_str());
}

void PipelineCache::save(bool final, bool waitForPipelines) try {
    if (path.empty() || !saving) return;
    const bool retried = skippedSave.exchange(false, std::memory_order_acq_rel);
    const auto skipped = [&] {
        if (waitForPipelines) return;
        {
            std::lock_guard guard(mutex);
            skippedSave.store(true, std::memory_order_release);
        }
        wake.notify_all();
    };
    std::lock_guard pathLock(pathMutex(path));
    const auto getData = context.Function<PFN_vkGetPipelineCacheData>("vkGetPipelineCacheData");
    const auto snapshot = [&] { return waitForPipelines ? synchronization.LockForSnapshot() : synchronization.TryLockForSnapshot(); };
    std::size_t liveBytes = 0;
    {
        auto synchronizationLock = snapshot();
        if (!synchronizationLock.owns_lock()) {
            skipped();
            return;
        }
        if (getData(context.device, cache, &liveBytes, nullptr) != VK_SUCCESS || liveBytes == 0) return;
    }

    auto lockPath = path;
    lockPath += ".lock";
    std::error_code lockError;
#ifdef _WIN32
    lockPath = ShaderRecompiler::NativeCachePath_nid_no_patch(lockPath, lockError);
#endif
    if (!lockError) std::filesystem::create_directories(lockPath.parent_path(), lockError);
    if (lockError) {
        std::fputs("[pipeline-cache] cannot prepare the cache lock directory; deferring save\n", stderr);
        return;
    }
    std::optional<CacheFileLock> fileLock(std::in_place, lockPath, false);
    if (waitForPipelines && fileLock->Busy()) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (fileLock->Busy()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            std::this_thread::sleep_until(std::min(deadline, now + std::chrono::milliseconds(SkippedSaveRetryMilliseconds)));
            fileLock.emplace(lockPath, false);
        }
    }
    if (!fileLock->Held()) {
        if (!fileLock->Busy()) std::fputs("[pipeline-cache] cannot lock the cache file; deferring save\n", stderr);
        else if (waitForPipelines) std::fputs("[pipeline-cache] cache file is busy; skipping this save\n", stderr);
        else skipped();
        return;
    }
    const auto onDisk = readHeader();
    if (!strippedOnLoad && liveBytes == settledBytes && onDisk == settledFile) return;
    const bool fileUnchanged = holdsFile && settledFile.has_value() && onDisk == settledFile;
    if (!fileUnchanged) holdsFile = false;
    const auto started = std::chrono::steady_clock::now();
    const auto settle = [&](const std::optional<FileHeader>& file) {
        settledBytes = liveBytes;
        settledFile = file;
    };
    auto disk = fileUnchanged ? File{} : readFile();
    if (disk.state == FileState::Unreadable) {
        std::fprintf(stderr, "[pipeline-cache] cannot read %s; not saving over it\n", path.string().c_str());
        return;
    }
    if (disk.state == FileState::Invalid) std::fprintf(stderr, "[pipeline-cache] replacing %s: %s\n", path.string().c_str(), disk.invalidReason);
    std::size_t floor = fileUnchanged ? (strippedOnLoad ? loadedBytes : std::max<std::size_t>(loadedBytes, settledFile->dataBytes)) : 0;
    VkPipelineCache merged = VK_NULL_HANDLE;
    bool mergedWithFile = false;
    struct DestroyMerged {
        const Context& context;
        VkPipelineCache& cache;
        void Reset() {
            if (cache == VK_NULL_HANDLE) return;
            context.Function<PFN_vkDestroyPipelineCache>("vkDestroyPipelineCache")(context.device, cache, nullptr);
            cache = VK_NULL_HANDLE;
        }
        ~DestroyMerged() { Reset(); }
    } destroyMerged{context, merged};
    if (disk.state == FileState::Valid) {
        const auto data = disk.Payload();
        VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        info.initialDataSize = data.size();
        info.pInitialData = data.data();
        const auto result = context.Function<PFN_vkCreatePipelineCache>("vkCreatePipelineCache")(context.device, &info, nullptr, &merged);
        if (result == VK_SUCCESS) {
            floor = std::max(loadedBytes, data.size());
            mergedWithFile = true;
        } else {
            merged = VK_NULL_HANDLE;
            std::fprintf(stderr, "[pipeline-cache] replacing %s: the driver refused it (Vulkan result %d)\n", path.string().c_str(), static_cast<int>(result));
        }
    }
    std::vector<std::byte>().swap(disk.contents);
    if (merged != VK_NULL_HANDLE) {
        auto synchronizationLock = snapshot();
        if (!synchronizationLock.owns_lock()) {
            skipped();
            return;
        }
        const auto result = context.Function<PFN_vkMergePipelineCaches>("vkMergePipelineCaches")(context.device, merged, 1, &cache);
        if (result != VK_SUCCESS) {
            std::fprintf(stderr, "[pipeline-cache] cannot merge into %s (Vulkan result %d); not saving over it\n", path.string().c_str(), static_cast<int>(result));
            return;
        }
    }
    const auto source = merged != VK_NULL_HANDLE ? merged : cache;
    std::size_t size = 0;
    std::vector<std::byte> file;
    std::byte* contents = nullptr;
#ifdef _WIN32
    std::unique_ptr<MappedCacheFile> mapped;
#endif
    {
        auto synchronizationLock = source == cache ? snapshot() : PipelineCacheSynchronization::SnapshotLock{};
        if (source == cache && !synchronizationLock.owns_lock()) {
            skipped();
            return;
        }
        if (getData(context.device, source, &size, nullptr) != VK_SUCCESS || size == 0) return;
        if (merged != VK_NULL_HANDLE && size == disk.header.dataBytes) {
            settle(disk.header);
            return;
        }
        const auto affordable = [&](std::uint64_t held) {
            if (final || size < CheckedSaveBytes) return true;
            const auto memory = hostMemory();
            const auto reserve = saveReserveBytes(memory);
            if (AffordsSave(memory.available, held, reserve, 0)) return true;
            if (AffordsSave(memory.available, held, reserve, putOffInARow)) {
                std::fprintf(stderr, "[pipeline-cache] saving %.1f KiB with %.0f MiB of host memory free, under the %.0f MiB that are to stay free (APS5_PIPELINE_CACHE_SAVE_FREE_MB): %llu saves in a row were put off\n", static_cast<double>(size) / 1024.0, static_cast<double>(memory.available) / 1048576.0, static_cast<double>(reserve) / 1048576.0, static_cast<unsigned long long>(putOffInARow));
                return true;
            }
            ++putOffInARow;
            const auto postponed = postponedSaves.fetch_add(1, std::memory_order_relaxed) + 1;
            static std::atomic<std::int64_t> nextReport{0};
            const auto now = static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
            auto due = nextReport.load(std::memory_order_relaxed);
            if (now >= due && nextReport.compare_exchange_strong(due, now + 60, std::memory_order_relaxed)) std::fprintf(stderr, "[pipeline-cache] not saving %.1f KiB now: the host has %.0f MiB of memory free, the save would hold %.0f MiB and %.0f MiB are to stay free (APS5_PIPELINE_CACHE_SAVE_FREE_MB); %llu saves put off so far\n", static_cast<double>(size) / 1024.0, static_cast<double>(memory.available) / 1048576.0, static_cast<double>(held) / 1048576.0, static_cast<double>(reserve) / 1048576.0, static_cast<unsigned long long>(postponed));
            return false;
        };
#ifdef _WIN32
        if (const auto from = mappedSaveFromBytes(); from.has_value() && size >= *from) {
            const auto window = saveWindowBytes();
            if (!affordable(window != 0 && window < size / 4 ? 4 * static_cast<std::uint64_t>(window) : size)) return;
            std::error_code error;
            const auto native = ShaderRecompiler::NativeCachePath_nid_no_patch(path, error);
            if (!error) {
                const auto sweep = MappedCacheFile::RemoveOrphans(native);
                if (sweep.removed != 0) std::fprintf(stderr, "[pipeline-cache] removed %zu abandoned mapped saves beside %s\n", sweep.removed, path.string().c_str());
                mapped = MappedCacheFile::Create(native, sizeof(FileHeader) + size, window, [](std::function<void()> body) { return Libc::StartHostThread(std::move(body)); });
            }
            if (mapped != nullptr) contents = mapped->Data();
            else std::fprintf(stderr, "[pipeline-cache] cannot map a new file beside %s; saving from a buffer\n", path.string().c_str());
        }
#endif
        if (contents == nullptr) {
            if (!affordable(size)) return;
            file.resize(sizeof(FileHeader) + size);
            contents = file.data();
        }
        putOffInARow = 0;
        const auto result = getData(context.device, source, &size, contents + sizeof(FileHeader));
        if (result != VK_SUCCESS && result != VK_INCOMPLETE) return;
    }
    destroyMerged.Reset();
    if (const auto problem = payloadProblem(std::span<const std::byte>(contents + sizeof(FileHeader), size), properties); problem != nullptr) {
        std::fprintf(stderr, "[pipeline-cache] not saving to %s: the driver returned %zu bytes that a later run would ignore (%s)\n", path.string().c_str(), size, problem);
        settle(onDisk);
        return;
    }
    if (size < floor) {
        std::fprintf(stderr, "[pipeline-cache] keeping %s: the merged cache has %.1f KiB, less than the %.1f KiB on disk or loaded at start\n", path.string().c_str(), static_cast<double>(size) / 1024.0, static_cast<double>(floor) / 1024.0);
        settle(fileUnchanged ? *settledFile : disk.header);
        return;
    }
#ifdef _WIN32
    if (mapped == nullptr && size >= 36u) {
#else
    if (size >= 36u) {
#endif
        std::vector<std::byte> vkData(file.begin() + sizeof(FileHeader), file.begin() + sizeof(FileHeader) + size);
        if (StripNvidiaPipelineCacheDict(vkData)) {
            size = vkData.size();
            file.resize(sizeof(FileHeader) + size);
            std::memcpy(file.data() + sizeof(FileHeader), vkData.data(), size);
            contents = file.data();
        }
    }
    const FileHeader header{FileMagic, FileFormat, size, ShaderRecompiler::HashBytes(std::span<const std::byte>(contents + sizeof(FileHeader), size))};
    std::memcpy(contents, &header, sizeof(header));
    bool throughMapping = false;
#ifdef _WIN32
    if (mapped != nullptr) {
        mappedWindows.fetch_add(mapped->WindowsOpened(), std::memory_order_relaxed);
        if (const auto failures = mapped->ReleaseFailures(); failures != 0) std::fprintf(stderr, "[pipeline-cache] %llu parts of the mapped file could not be written out or dropped from the working set while the driver filled it\n", static_cast<unsigned long long>(failures));
        if (!mapped->Commit(sizeof(FileHeader) + size)) {
            std::fprintf(stderr, "[pipeline-cache] cannot write %s\n", path.string().c_str());
            return;
        }
        mapped.reset();
        mappedSaves.fetch_add(1, std::memory_order_relaxed);
        throughMapping = true;
    }
#endif
    if (!throughMapping) {
        file.resize(sizeof(FileHeader) + size);
        if (!ShaderRecompiler::WriteFileAtomically(path, file)) {
            std::fprintf(stderr, "[pipeline-cache] cannot write %s\n", path.string().c_str());
            return;
        }
    }
    settle(header);
    strippedOnLoad = false;
    if (source == cache) holdsFile = true;
    if (retried) std::fprintf(stderr, "[pipeline-cache] saved after a skipped save: %.1f KiB to %s in %.1f ms\n", static_cast<double>(size) / 1024.0, path.string().c_str(), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    else if (final || profiling()) std::fprintf(stderr, "[pipeline-cache] saved %.1f KiB to %s in %.1f ms%s%s%s\n", static_cast<double>(size) / 1024.0, path.string().c_str(), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(), mergedWithFile ? " (merged with the file)" : "", throughMapping ? " (written through a mapped file)" : "", final ? " (teardown)" : "");
} catch (const std::bad_alloc&) {
    std::fputs("[pipeline-cache] save skipped: host memory exhausted\n", stderr);
}

std::uint64_t PipelineCache::MappedSaves() {
    return mappedSaves.load(std::memory_order_relaxed);
}

std::uint64_t PipelineCache::MappedSaveWindows() {
    return mappedWindows.load(std::memory_order_relaxed);
}

std::optional<std::uint64_t> PipelineCache::ParseSetting(std::string_view text, unsigned shift) {
    std::uint64_t value = 0;
    const auto* end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
    if (value > (std::numeric_limits<std::uint64_t>::max() >> shift)) return std::nullopt;
    return value << shift;
}

std::uint64_t PipelineCache::LoadedBytes() {
    return loadedTotal.load(std::memory_order_relaxed);
}

std::uint64_t PipelineCache::PostponedSaves() {
    return postponedSaves.load(std::memory_order_relaxed);
}

bool PipelineCache::AffordsSave(std::uint64_t available, std::uint64_t held, std::uint64_t reserve, std::uint64_t putOffInARow) {
    if (reserve == 0 || available == 0) return true;
    if (available < held) return false;
    return available - held >= reserve || putOffInARow >= PutOffsBeforeForcedSave;
}

void PipelineCache::SaveNow() {
    save(false, true);
}

void PipelineCache::SaveUnlessBusy() {
    save(false, false);
}

void PipelineCache::RequestSave() {
    if (path.empty()) return;
    {
        std::lock_guard lock(mutex);
        saveRequested = true;
    }
    wake.notify_one();
}

std::chrono::seconds PipelineCache::SaveInterval() {
    constexpr auto name = "APS5_PIPELINE_CACHE_SAVE_INTERVAL_S";
    constexpr std::uint64_t longestSeconds = 100ull * 365u * 24u * 60u * 60u;
    const auto value = setting(name, std::getenv(name), 0u, 4u).value_or(SaveIntervalSeconds);
    return std::chrono::seconds(std::min(value, longestSeconds));
}

void PipelineCache::run() {
    std::unique_lock lock(mutex);
    const auto interval = SaveInterval();
    const auto woken = [&] { return stopping || saveRequested || skippedSave.load(std::memory_order_acquire); };
    for (;;) {
        if (skippedSave.load(std::memory_order_acquire)) {
            static_cast<void>(wake.wait_for(lock, std::chrono::milliseconds(SkippedSaveRetryMilliseconds), [&] { return stopping || saveRequested; }));
        } else {
            bool interrupted = true;
            if (interval.count() == 0) wake.wait(lock, woken);
            else interrupted = wake.wait_for(lock, interval, woken);
            if (interrupted && !stopping && !saveRequested) continue;
        }
        if (stopping) break;
        saveRequested = false;
        lock.unlock();
        SaveUnlessBusy();
        lock.lock();
    }
}

namespace {

std::uint32_t readLe32(const std::byte* data, std::size_t offset) {
    std::uint32_t value = 0;
    std::memcpy(&value, data + offset, sizeof(value));
    return value;
}

std::uint64_t readLe64(const std::byte* data, std::size_t offset) {
    std::uint64_t value = 0;
    std::memcpy(&value, data + offset, sizeof(value));
    return value;
}

void writeLe32(std::byte* data, std::uint32_t value) {
    std::memcpy(data, &value, sizeof(value));
}

void appendLe32(std::vector<std::byte>& out, std::uint32_t value) {
    const auto at = out.size();
    out.resize(at + sizeof(value));
    std::memcpy(out.data() + at, &value, sizeof(value));
}

void appendLe64(std::vector<std::byte>& out, std::uint64_t value) {
    const auto at = out.size();
    out.resize(at + sizeof(value));
    std::memcpy(out.data() + at, &value, sizeof(value));
}

std::uint64_t nvFmix64(std::uint64_t k) {
    k ^= k >> 33u;
    k *= 0xff51afd7ed558ccdull;
    k ^= k >> 33u;
    k *= 0xc4ceb9fe1a85ec53ull;
    k ^= k >> 33u;
    return k;
}

std::uint64_t nvPipelineCacheHash64(const std::byte* data, std::size_t len) {
    std::uint64_t c1 = 0x87c37b91114253d5ull;
    std::uint64_t c2 = 0x4cf5ad432745937full;
    std::uint64_t h1 = 0x9368e53c2f6af274ull;
    std::uint64_t h2 = 0x586dcd208f7cd3fdull;
    const std::size_t blocks = len / 16u;
    for (std::size_t i = 0; i < blocks; ++i) {
        std::uint64_t k1 = readLe64(data, i * 16u);
        std::uint64_t k2 = readLe64(data, i * 16u + 8u);
        k1 = std::rotl(k1 * c1, 23) * c2;
        k2 = std::rotl(k2 * c2, 23) * c1;
        c2 = c2 * 5ull + 0x6bce6396ull;
        h1 ^= k1;
        h1 += h2;
        h2 = std::rotl(h2, 41);
        h2 ^= k2;
        h2 += h1;
        h1 = h1 * 3ull + 0x52dce729ull;
        h2 = h2 * 3ull + 0x38495ab5ull;
        c1 = (c1 + 0x18b29decull) * 5ull;
    }
    const std::size_t rem = len & 15u;
    if (rem != 0u) {
        const std::byte* tail = data + blocks * 16u;
        std::uint64_t k1 = 0;
        std::uint64_t k2 = 0;
        for (std::size_t i = rem; i-- > 0u;) {
            const auto byte = static_cast<std::uint64_t>(static_cast<std::uint8_t>(tail[i]));
            if (i >= 8u) k2 = (k2 << 8u) | byte;
            else k1 = (k1 << 8u) | byte;
        }
        k1 = std::rotl(k1 * c1, 23) * c2;
        k2 = std::rotl(k2 * c2, 23) * c1;
        h1 ^= k1;
        h1 += h2;
        h2 = std::rotl(h2, 41);
        h2 ^= k2;
        h2 += h1;
        h1 = h1 * 3ull + 0x52dce729ull;
        h2 = h2 * 3ull + 0x38495ab5ull;
    }
    h2 ^= static_cast<std::uint64_t>(len);
    h1 += h2;
    h2 += h1;
    h1 = nvFmix64(h1);
    h2 = nvFmix64(h2);
    return h1 + h2;
}

}

bool StripNvidiaPipelineCacheDict(std::vector<std::byte>& blob) {
    if (blob.size() < 36u) return false;
    const std::byte* base = blob.data();
    if (readLe32(base, 0) != 32u || readLe32(base, 4) != 1u || readLe32(base, 8) != 0x10deu) return false;
    const std::uint32_t entryCount = readLe32(base, 32);
    if (entryCount < 2u) return false;
    struct ParsedEntry {
        std::size_t off;
        std::uint32_t sz;
        bool isDict;
    };
    std::vector<ParsedEntry> entries;
    entries.reserve(entryCount);
    std::size_t off = 36u;
    bool anyDict = false;
    for (std::uint32_t i = 0; i < entryCount; ++i) {
        if (off + 60u > blob.size()) return false;
        const std::uint32_t sz = readLe32(base, off + 16u);
        if (sz > blob.size() - (off + 60u)) return false;
        if (readLe32(base, off + 20u) != 0x564b5043u || readLe32(base, off + 52u) != sz) return false;
        const bool isDict = std::memcmp(base + off + 8u, "_NVDICT_", 8) == 0;
        if (isDict) anyDict = true;
        entries.push_back({off, sz, isDict});
        off += 60u + sz;
    }
    if (off != blob.size() || !anyDict) return false;

    struct ZstdGuards {
        ZSTD_DCtx* dctx = ZSTD_createDCtx();
        ZSTD_CCtx* cctx = ZSTD_createCCtx();
        std::unordered_map<std::uint32_t, ZSTD_DDict*> ddicts;
        ~ZstdGuards() {
            for (auto& [id, ddict] : ddicts) {
                if (ddict != nullptr) ZSTD_freeDDict(ddict);
            }
            if (cctx != nullptr) ZSTD_freeCCtx(cctx);
            if (dctx != nullptr) ZSTD_freeDCtx(dctx);
        }
    } zstd;
    if (zstd.dctx == nullptr || zstd.cctx == nullptr) return false;

    for (const auto& entry : entries) {
        if (!entry.isDict || entry.sz < 8u) continue;
        const std::byte* payload = base + entry.off + 60u;
        if (readLe32(payload, 0) != 0xec30a437u) continue;
        const std::uint32_t dictId = readLe32(payload, 4);
        if (!zstd.ddicts.contains(dictId)) {
            ZSTD_DDict* ddict = ZSTD_createDDict(payload, entry.sz);
            if (ddict == nullptr) return false;
            zstd.ddicts.emplace(dictId, ddict);
        }
    }

    std::vector<std::byte> out;
    out.reserve(blob.size());
    out.insert(out.end(), blob.begin(), blob.begin() + 36);
    std::uint32_t newCount = 0;
    std::vector<std::byte> raw;
    std::vector<std::byte> comp;

    for (const auto& entry : entries) {
        if (entry.isDict) continue;
        const std::byte* entryPtr = base + entry.off;
        const std::byte* payload = entryPtr + 60u;
        const bool isDictCompressed = entry.sz >= 9u && readLe32(payload, 4) == 0xfd2fb528u && (static_cast<std::uint8_t>(payload[8]) & 0x03u) != 0u;
        if (isDictCompressed) {
            const std::uint32_t usz = readLe32(payload, 0);
            const std::uint32_t dictId = ZSTD_getDictID_fromFrame(payload + 4, entry.sz - 4u);
            const auto foundDict = zstd.ddicts.find(dictId);
            if (usz == 0u || foundDict == zstd.ddicts.end()) return false;
            raw.resize(usz);
            const std::size_t decSize = ZSTD_decompress_usingDDict(zstd.dctx, raw.data(), usz, payload + 4, entry.sz - 4u, foundDict->second);
            if (ZSTD_isError(decSize) || decSize != usz) return false;
            const std::size_t bound = ZSTD_compressBound(usz);
            comp.resize(bound);
            const std::size_t compSize = ZSTD_compressCCtx(zstd.cctx, comp.data(), bound, raw.data(), usz, 1);
            if (ZSTD_isError(compSize)) return false;
            const std::uint32_t newSz = static_cast<std::uint32_t>(4u + compSize);
            std::vector<std::byte> newPayload(newSz);
            writeLe32(newPayload.data(), usz);
            std::memcpy(newPayload.data() + 4u, comp.data(), compSize);
            const std::uint64_t newH8 = nvPipelineCacheHash64(newPayload.data(), newSz);
            out.insert(out.end(), entryPtr, entryPtr + 16);
            appendLe32(out, newSz);
            out.insert(out.end(), entryPtr + 20, entryPtr + 44);
            appendLe64(out, newH8);
            appendLe32(out, newSz);
            appendLe32(out, 0u);
            out.insert(out.end(), newPayload.begin(), newPayload.end());
        } else {
            out.insert(out.end(), entryPtr, entryPtr + 60u + entry.sz);
        }
        ++newCount;
    }

    writeLe32(out.data() + 32, newCount);
    blob.swap(out);
    return true;
}

}
