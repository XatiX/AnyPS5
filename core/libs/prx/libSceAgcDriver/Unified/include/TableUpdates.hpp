#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLEUPDATES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLEUPDATES_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace AgcDriver::DriverDetail {
struct Submission;
class ShaderRegistry;
}

namespace AgcDriver::Unified::TableUpdates {

struct Point {
    std::uint32_t queue = ~0u;
    std::uint64_t submission = 0;
    std::uint32_t offset = 0;

    [[nodiscard]] bool Present() const { return queue != ~0u; }
    bool operator==(const Point&) const = default;
};

struct Scatter {
    static constexpr std::uint32_t ThreadsPerGroup = 64;
    static constexpr std::uint32_t Skipped = ~0u;

    std::uint64_t slots = 0;
    std::uint64_t entries = 0;
    std::uint64_t table = 0;
    std::uint32_t count = 0;
    std::uint32_t tableSlots = 0;
    std::uint32_t entryBytes = 32;
    std::uint32_t slotBytes = 32;

    [[nodiscard]] std::uint64_t TableBytes() const { return static_cast<std::uint64_t>(tableSlots) * slotBytes; }
};

enum class Cover : std::uint8_t { None, Some, All };

[[nodiscard]] std::uint32_t ScatterEntryBytes(std::span<const std::uint32_t> code);
[[nodiscard]] std::uint32_t ScatterEntryBytes(const DriverDetail::ShaderRegistry& shaders, std::uint64_t program);

struct CommandView {
    std::span<const std::uint32_t> commands;
    std::function<const std::vector<std::uint32_t>*(std::size_t cursor)> registerList;
    std::function<std::size_t(std::size_t cursor)> conditionalEnd;
};

[[nodiscard]] std::optional<std::uint32_t> LastTableWrite(const CommandView& view, const std::function<bool(std::uint64_t program)>& writesTable);
[[nodiscard]] std::optional<Scatter> DecodeScatter(std::span<const std::uint32_t> userData, std::uint32_t groups, std::uint32_t entryBytes);

class History {
public:
    static constexpr std::size_t Versions = 4;
    static constexpr std::uint32_t UnitBytes = 16;
    static constexpr std::uint32_t BlockBytes = 256;
    static constexpr std::uint64_t MaxTableBytes = std::uint64_t{4} << 20u;
    static constexpr std::size_t MaxTables = 4;
    static constexpr std::size_t MaxHeldTables = 32;

    bool Note(const Scatter& scatter, const Point& at, std::span<const std::uint32_t> slots, std::span<const std::uint32_t> words, std::span<const std::byte> initial = {});
    [[nodiscard]] bool Holds(const Scatter& scatter) const;
    void Drop(std::uint64_t address, std::uint64_t bytes);
    [[nodiscard]] Cover Read(std::uint64_t address, std::uint64_t bytes, const Point& at, std::span<std::byte> out) const;
    [[nodiscard]] std::uint64_t Stamp(std::uint64_t address, std::uint64_t bytes, const Point& at) const;
    [[nodiscard]] bool Overlaps(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool WrittenByOther(std::uint32_t queue) const;

private:
    struct Version {
        std::uint64_t submission = 0;
        std::uint32_t queue = ~0u;
        std::uint32_t offset = 0;
        std::array<std::byte, UnitBytes> bytes{};
    };
    struct Unit {
        std::uint32_t next = 0;
        std::array<Version, Versions> versions{};
    };
    struct Block {
        std::atomic<std::uint64_t> content{0};
        std::atomic<std::uint64_t> submission{0};
        std::atomic<std::uint64_t> place{0};
    };
    struct Table {
        Table(std::uint64_t address, std::uint64_t size);

        std::uint64_t base = 0;
        std::uint64_t bytes = 0;
        std::vector<Unit> units;
        std::unique_ptr<std::atomic<std::uint64_t>[]> latest;
        std::unique_ptr<Block[]> blocks;
        std::atomic<std::uint64_t> sequence{0};
        std::atomic<std::size_t> unknown{0};
        std::atomic<bool> ordered{true};
        Point newest;

        [[nodiscard]] std::uint64_t End() const { return base + bytes; }
    };

    [[nodiscard]] static bool sees(const Point& reader, const Point& update);
    [[nodiscard]] static std::uint64_t visibleContent(const Table& table, std::uint64_t from, std::uint64_t to, const Point& at);
    [[nodiscard]] static bool copyLatest(const Table& table, std::uint64_t from, std::uint64_t to, const Point& at, std::byte* out);
    static void store(Table& table, std::size_t unit, const Point& at, const std::byte* bytes);
    [[nodiscard]] Table* find(const Scatter& scatter) const;

    mutable SrwMutex mutex;
    std::vector<std::unique_ptr<Table>> held;
    std::array<std::atomic<Table*>, MaxTables> tables{};
    std::atomic<std::uint64_t> lowest{~std::uint64_t{0}};
    std::atomic<std::uint64_t> highest{0};
    std::atomic<std::uint64_t> writers{0};
};

class AppliedPoints {
public:
    static constexpr std::size_t Kept = 256;

    void Note(const Point& at);
    [[nodiscard]] bool Contains(const Point& at) const;

private:
    mutable SrwMutex mutex;
    std::array<Point, Kept> points{};
    std::size_t next = 0;
};

class DecodeOrder {
public:
    using LastWrite = std::function<std::optional<std::uint32_t>()>;

    struct Item {
        std::uint64_t submission = 0;
        SrwMutex mutex;
        LastWrite find;
        std::optional<std::uint32_t> last{UntilDecoded};
        std::atomic<std::uint64_t> applied{0};
        std::atomic<bool> decoded{false};
    };

    struct Write {
        std::shared_ptr<const Item> item;
        std::uint32_t offset = 0;

        [[nodiscard]] bool Pending() const { return item != nullptr && !item->decoded.load(std::memory_order_acquire) && item->applied.load(std::memory_order_acquire) <= offset; }
    };

    void NotePushed(std::uint32_t queue, std::uint64_t submission, LastWrite lastWrite = {});
    void NoteApplied(const Point& at);
    void NoteDecoded(std::uint32_t queue, std::uint64_t submission);
    [[nodiscard]] bool EarlierPending(std::uint32_t queue, std::uint64_t submission) const;
    [[nodiscard]] Write EarlierWrite(std::uint32_t queue, std::uint64_t submission) const;

private:
    static constexpr std::size_t Queues = 64;
    static constexpr std::uint32_t UntilDecoded = ~0u;
    struct Lane {
        mutable SrwMutex mutex;
        std::deque<std::shared_ptr<Item>> pending;
        std::atomic<std::uint64_t> oldest{~std::uint64_t{0}};
    };
    std::array<Lane, Queues> lanes;
};

[[nodiscard]] bool Enabled();
[[nodiscard]] bool Tracks(std::uint64_t address, std::uint64_t bytes);
[[nodiscard]] Cover Read(std::uint64_t address, std::uint64_t bytes, std::span<std::byte> out);
[[nodiscard]] std::uint64_t Stamp(std::uint64_t address, std::uint64_t bytes);
[[nodiscard]] std::uint64_t Changes();
void Apply(const Scatter& scatter, const Point& at);
void Drop(std::uint64_t address, std::uint64_t bytes, std::uint64_t program = 0);
void NoteWrite(const Point& at, std::uint64_t address, std::uint64_t bytes, std::uint64_t program);
void NotePushed(const std::shared_ptr<const DriverDetail::Submission>& submission);
void NoteApplied(const Point& at);
void NoteDecoded(std::uint32_t queue, std::uint64_t submission);
void AwaitEarlier(const Point& at);
[[nodiscard]] std::string Line();

class PointScope {
public:
    explicit PointScope(const Point& at);
    ~PointScope();
    PointScope(const PointScope&) = delete;
    PointScope& operator=(const PointScope&) = delete;

private:
    const Point* previous;
    Point point;
};

}

#endif
