#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLERESOLUTIONS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLERESOLUTIONS_HPP

#include "Optimization/ResourceMaterializer.hpp"
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Unified::Tables {

inline constexpr std::size_t ResolutionKeyEntries = 64;
inline constexpr std::size_t ResolutionBytes = std::size_t{256} << 20u;
inline constexpr std::uint64_t ResolutionIdleFinds = 16384;
inline constexpr std::uint64_t ResolutionIdleChecks = 4;

struct ResolutionCounts {
    std::uint64_t hits = 0;
    std::uint64_t contentHits = 0;
    std::uint64_t fresh = 0;
    std::uint64_t changed = 0;
    std::uint64_t samplersChanged = 0;
    std::uint64_t changedTables = 0;
    std::uint64_t changedBase = 0;
    std::uint64_t movedOnly = 0;
    std::uint64_t movedWords = 0;
    std::uint64_t movedMore = 0;
    std::uint64_t movePatched = 0;
    std::uint64_t moveMismatches = 0;
    std::uint64_t wordsDiffering = 0;
    std::uint64_t wordsCompared = 0;
    std::uint64_t patchRefused = 0;
    std::map<std::string, std::uint64_t> refusals;
    std::uint64_t changedSize = 0;
    std::uint64_t changedKeys = 0;
    std::uint64_t changedFlags = 0;
    std::uint64_t changedPointers = 0;
    std::uint64_t changedCodes = 0;
    std::uint64_t changedViews = 0;
    std::uint64_t changedWords = 0;
    std::uint64_t changedIdentities = 0;
    std::uint64_t evicted = 0;
    std::uint64_t held = 0;
    std::uint64_t bytes = 0;
};

[[nodiscard]] bool SameColumns(const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& left, const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& right, bool byContent);
[[nodiscard]] std::vector<ShaderRecompiler::DescriptorValue> DirectSamplers(const ShaderRecompiler::ShaderInfo& info, const ShaderRecompiler::ResourceSnapshot& snapshot);

class TableResolutions {
public:
    using Resolve = std::function<std::shared_ptr<const ShaderRecompiler::ResolvedImageTables>()>;

    explicit TableResolutions(std::size_t budget = ResolutionBytes, bool comparesContent = true, std::uint64_t idleFinds = 0) : budget(budget), comparesContent(comparesContent), idleFinds(idleFinds) {}

    [[nodiscard]] std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> Find(const ShaderRecompiler::ShaderInfo& info, const ShaderRecompiler::ResourceSnapshot& snapshot, std::uint64_t memoKey, const Resolve& resolve);
    [[nodiscard]] ResolutionCounts Counts() const;

private:
    struct Entry {
        std::uint64_t memoKey = 0;
        std::vector<ShaderRecompiler::ImageTableColumnSnapshot> tables;
        std::vector<ShaderRecompiler::ImageTableColumnSnapshot> nested;
        std::vector<ShaderRecompiler::DescriptorValue> samplers;
        std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> resolved;
        std::size_t bytes = 0;
        std::uint64_t used = 0;
        std::uint64_t found = 0;
    };
    using Order = std::list<Entry>;

    void insert(Entry entry);
    void evictEntry(Order::iterator target);
    void evictOldest();
    void evictIdle();

    std::size_t budget;
    bool comparesContent;
    std::uint64_t idleFinds;
    std::uint64_t finds = 0;
    std::uint64_t idleCheck = 0;
    Order order;
    std::unordered_map<std::uint64_t, std::vector<Order::iterator>> byKey;
    std::size_t bytes = 0;
    std::uint64_t clock = 0;
    ResolutionCounts counts;
    std::vector<ShaderRecompiler::DescriptorValue> samplersScratch;
};

}

#endif
