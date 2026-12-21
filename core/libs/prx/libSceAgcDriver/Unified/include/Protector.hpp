#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PROTECTOR_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PROTECTOR_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <vector>

namespace AgcDriver::Unified {

struct ProtectorCounts {
    std::uint64_t calls = 0;
    std::uint64_t bytes = 0;
    std::uint64_t neverArmed = 0;
    std::uint64_t failures = 0;
    std::uint64_t deferred = 0;
    std::uint64_t splitCalls = 0;
    std::uint64_t skippedBytes = 0;
    std::uint64_t tracked = 0;
    std::uint64_t held = 0;
};

class Protector {
public:
    using Tracker = bool (*)(std::uintptr_t address, std::size_t bytes, std::uint32_t protection, bool* held);

    void Track(Tracker tracker);
    using StackQuery = bool (*)(std::uintptr_t address, std::size_t bytes, std::uintptr_t* begin, std::uintptr_t* end);
    void KeepStacksDirty(PageTable& pages, StackQuery query, std::function<void()> reopened);
    void NeverArm(std::uint64_t address, std::uint64_t size);
    void AllowArm(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] bool NeverArmed(std::uint64_t address) const;
    [[nodiscard]] static bool Readable(std::uint64_t address);
    static void QueryReadableBatch(std::span<const std::uint64_t> addresses, std::vector<std::uint8_t>& readable);
    [[nodiscard]] static const char* RegionKind(std::uint64_t address);
    [[nodiscard]] static bool SectionBacked(std::uint64_t address);
    [[nodiscard]] static std::vector<DirtyRange> ReadableRanges(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] static bool ReadableSpan(std::uint64_t address, std::uint64_t& begin, std::uint64_t& end);
    [[nodiscard]] bool ArmPlanes(std::span<const ProtectionChange> prior);
    std::size_t Apply(std::span<const ProtectionChange> changes, bool* held = nullptr);
    bool Open(std::uint64_t address, std::uint64_t size, bool* held = nullptr);
    void Defer(std::span<const ProtectionChange> changes);
    std::size_t Flush();
    [[nodiscard]] ProtectorCounts Counts() const;

private:
    friend class MemoryCore;
    struct ProbeWalk {
        int pid = 0;
    };
#ifndef _WIN32
    static bool probe(std::uint64_t address, ProbeWalk* walk, std::uint64_t* pidCalls);
#endif

    std::size_t applyLocked(std::span<const ProtectionChange> changes, bool* held = nullptr);
    bool protect(std::uint64_t address, std::uint64_t size, Protection protection, bool* held);
    void reopenStacks(const ProtectionChange& change);

    mutable SrwMutex mutex;
    std::map<std::uint64_t, std::uint64_t> excluded;
    std::vector<ProtectionChange> pending;
    ProtectorCounts counts;
    std::atomic<Tracker> tracker{nullptr};
    PageTable* stackPages = nullptr;
    StackQuery stackQuery = nullptr;
    std::function<void()> stackReopened;
    std::atomic<std::uint64_t> openCalls{0};
    std::atomic<std::uint64_t> openBytes{0};
    std::atomic<std::uint64_t> openFailures{0};
    std::atomic<std::uint64_t> openHeld{0};
};

}

#endif
