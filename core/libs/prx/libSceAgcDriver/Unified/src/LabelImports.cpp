#include "prx/libSceAgcDriver/Unified/include/LabelImports.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <vector>

namespace AgcDriver::Unified::LabelImports {

namespace {

constexpr std::uint64_t RegionBytes = 64u * 1024u;

struct Region {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* host = nullptr;
    bool failed = false;
};

struct Table {
    std::mutex mutex;
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    std::uint64_t mapGeneration = 0;
    std::map<std::uint64_t, Region> regions;
    std::vector<Region> retired;
    std::atomic<std::uint64_t> created{0};
    std::atomic<std::uint64_t> refused{0};
    std::atomic<std::uint64_t> served{0};

    void destroyRegion(const Region& region) const {
        if (region.failed) return;
        if (device != VK_NULL_HANDLE) {
            if (region.buffer != VK_NULL_HANDLE && destroyBuffer != nullptr) destroyBuffer(device, region.buffer, nullptr);
            if (region.memory != VK_NULL_HANDLE && freeMemory != nullptr) freeMemory(device, region.memory, nullptr);
        }
#ifdef _WIN32
        if (region.host != nullptr) GuestArena::GuestArenaUnmapAlias_nid_postfix(region.host);
#endif
    }

    void destroyAll() {
        for (const auto& [base, region] : regions) destroyRegion(region);
        regions.clear();
        for (const auto& region : retired) destroyRegion(region);
        retired.clear();
    }
};

Table& table() {
    static auto& shared = *new Table();
    return shared;
}

#if defined(_WIN32) || defined(__linux__)
std::optional<std::uint32_t> coherentType(const Graphics::Context& context, std::uint32_t types) {
    constexpr VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (std::uint32_t index = 0; index < context.memory.memoryTypeCount; ++index) {
        if ((types & (1u << index)) != 0 && (context.memory.memoryTypes[index].propertyFlags & coherent) == coherent) return index;
    }
    return std::nullopt;
}

Region import(const Graphics::Context& context, std::uint64_t base) {
    Region region;
    region.failed = true;
#ifdef _WIN32
    bool boundsRefused = false;
    void* host = GuestArena::GuestArenaMapAliasForImport_nid_no_patch(static_cast<std::uintptr_t>(base), static_cast<std::size_t>(RegionBytes), &boundsRefused);
#else
    void* host = GuestArena::GuestArenaViewAddress_nid_no_patch(static_cast<std::uintptr_t>(base), static_cast<std::size_t>(RegionBytes));
    if (host != nullptr && context.hostImportAlignment != 0u && reinterpret_cast<std::uintptr_t>(host) % context.hostImportAlignment != 0u) host = nullptr;
#endif
    if (host == nullptr) return region;
    const auto unmapHost = [&] {
#ifdef _WIN32
        GuestArena::GuestArenaUnmapAlias_nid_postfix(host);
#endif
    };
    VkMemoryHostPointerPropertiesEXT pointer{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (context.Function<PFN_vkGetMemoryHostPointerPropertiesEXT>("vkGetMemoryHostPointerPropertiesEXT")(context.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &pointer) != VK_SUCCESS) {
        unmapHost();
        return region;
    }
    const VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &external};
    info.size = RegionBytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buffer = VK_NULL_HANDLE;
    if (context.Function<PFN_vkCreateBuffer>("vkCreateBuffer")(context.device, &info, nullptr, &buffer) != VK_SUCCESS) {
        unmapHost();
        return region;
    }
    VkMemoryRequirements requirements{};
    context.Function<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements")(context.device, buffer, &requirements);
    const auto type = coherentType(context, requirements.memoryTypeBits & pointer.memoryTypeBits);
    const auto destroy = context.Function<PFN_vkDestroyBuffer>("vkDestroyBuffer");
    if (!type) {
        destroy(context.device, buffer, nullptr);
        unmapHost();
        return region;
    }
    const VkImportMemoryHostPointerInfoEXT pointerInfo{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host};
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &pointerInfo};
    allocation.allocationSize = RegionBytes;
    allocation.memoryTypeIndex = *type;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (context.Function<PFN_vkAllocateMemory>("vkAllocateMemory")(context.device, &allocation, nullptr, &memory) != VK_SUCCESS) {
        destroy(context.device, buffer, nullptr);
        unmapHost();
        return region;
    }
    if (context.Function<PFN_vkBindBufferMemory>("vkBindBufferMemory")(context.device, buffer, memory, 0) != VK_SUCCESS) {
        destroy(context.device, buffer, nullptr);
        context.Function<PFN_vkFreeMemory>("vkFreeMemory")(context.device, memory, nullptr);
        unmapHost();
        return region;
    }
    region.buffer = buffer;
    region.memory = memory;
    region.host = host;
    region.failed = false;
    return region;
}
#else

Region import(const Graphics::Context&, std::uint64_t) {
    Region region;
    region.failed = true;
    return region;
}
#endif

}

std::optional<Target> For(const Graphics::Context& context, std::uint64_t address, std::uint64_t bytes) {
    if (!context.hostPointerImport || bytes == 0) return std::nullopt;
    const auto base = address & ~(RegionBytes - 1u);
    if (address + bytes > base + RegionBytes) return std::nullopt;
    auto& shared = table();
    std::lock_guard lock(shared.mutex);
    const auto curMapGen = GuestAllocations::GuestAllocationsMapGeneration_nid_postfix();
    if (shared.device != context.device) {
        shared.destroyAll();
        shared.device = context.device;
        shared.destroyBuffer = context.Function<PFN_vkDestroyBuffer>("vkDestroyBuffer");
        shared.freeMemory = context.Function<PFN_vkFreeMemory>("vkFreeMemory");
        shared.mapGeneration = curMapGen;
    } else if (shared.mapGeneration != curMapGen) {
        for (auto& [base, region] : shared.regions) {
            if (!region.failed) shared.retired.push_back(region);
        }
        shared.regions.clear();
        shared.mapGeneration = curMapGen;
    }
    auto found = shared.regions.find(base);
    if (found == shared.regions.end()) {
        found = shared.regions.emplace(base, import(context, base)).first;
        (found->second.failed ? shared.refused : shared.created).fetch_add(1, std::memory_order_relaxed);
        if (found->second.failed && shared.refused.load(std::memory_order_relaxed) <= 8u) std::fprintf(stderr, "[recode-label-imports] could not import the label region 0x%llx\n", static_cast<unsigned long long>(base));
    }
    if (found->second.failed) return std::nullopt;
    shared.served.fetch_add(1, std::memory_order_relaxed);
    return Target{found->second.buffer, address - base};
}

std::string Line() {
    auto& shared = table();
    char text[160];
    std::snprintf(text, sizeof(text), "label imports %llu regions, %llu refused, %llu stores", static_cast<unsigned long long>(shared.created.load()), static_cast<unsigned long long>(shared.refused.load()), static_cast<unsigned long long>(shared.served.load()));
    return text;
}

}
