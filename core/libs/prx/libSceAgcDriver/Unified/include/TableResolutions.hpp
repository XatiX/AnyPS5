#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLERESOLUTIONS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLERESOLUTIONS_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include <array>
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

struct PreparedTables;

[[nodiscard]] bool SameColumns(const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& left, const std::vector<ShaderRecompiler::ImageTableColumnSnapshot>& right, bool byContent);
[[nodiscard]] std::vector<ShaderRecompiler::DescriptorValue> DirectSamplers(const ShaderRecompiler::ShaderInfo& info, const ShaderRecompiler::ResourceSnapshot& snapshot);

class TableResolutions {
public:
    using Resolve = std::function<std::shared_ptr<const ShaderRecompiler::ResolvedImageTables>()>;
    using Prepare = std::function<std::shared_ptr<PreparedTables>(const ShaderRecompiler::ResolvedImageTables&)>;

    struct Found {
        std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> tables;
        std::shared_ptr<PreparedTables> prepared;
    };

    explicit TableResolutions(std::size_t budget = ResolutionBytes, bool comparesContent = true, std::uint64_t idleFinds = 0) : budget(budget), comparesContent(comparesContent), idleFinds(idleFinds) {}

    [[nodiscard]] std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> Find(const ShaderRecompiler::ShaderInfo& info, const ShaderRecompiler::ResourceSnapshot& snapshot, std::uint64_t memoKey, const Resolve& resolve) { return FindPrepared(info, snapshot, memoKey, resolve, {}).tables; }
    [[nodiscard]] Found FindPrepared(const ShaderRecompiler::ShaderInfo& info, const ShaderRecompiler::ResourceSnapshot& snapshot, std::uint64_t memoKey, const Resolve& resolve, const Prepare& prepare);
    [[nodiscard]] ResolutionCounts Counts() const;

private:
    struct Entry;
    using Order = std::list<std::shared_ptr<Entry>>;
    struct Columns {
        std::vector<ShaderRecompiler::ImageTableColumnSnapshot> tables;
        std::vector<ShaderRecompiler::ImageTableColumnSnapshot> nested;
    };
    struct Entry {
        std::uint64_t memoKey = 0;
        std::uint64_t content = 0;
        std::shared_ptr<const Columns> columns;
        std::vector<ShaderRecompiler::DescriptorValue> samplers;
        std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> resolved;
        std::shared_ptr<PreparedTables> prepared;
        std::size_t bytes = 0;
        std::uint64_t used = 0;
        std::uint64_t found = 0;
        bool held = false;
        typename Order::iterator at;
    };

    using Dropped = std::vector<std::shared_ptr<Entry>>;

    void insert(const std::shared_ptr<Entry>& entry, Dropped& dropped);
    void evictEntry(const std::shared_ptr<Entry>& target, Dropped& dropped);
    void evictIdle(Dropped& dropped);

    static constexpr std::size_t ContentLocks = 256;

    std::array<SrwMutex, ContentLocks> contentLocks;
    mutable SrwMutex mutex;
    std::size_t budget;
    bool comparesContent;
    std::uint64_t idleFinds;
    std::uint64_t finds = 0;
    Order order;
    std::unordered_map<std::uint64_t, std::vector<std::shared_ptr<Entry>>> byKey;
    std::size_t bytes = 0;
    std::uint64_t clock = 0;
    ResolutionCounts counts;
};

}

#endif
