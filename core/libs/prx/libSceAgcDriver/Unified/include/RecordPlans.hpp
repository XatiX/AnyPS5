#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDPLANS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDPLANS_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Unified::RecordPlans {

inline constexpr std::uint64_t IdleFrames = 8;
inline constexpr std::uint64_t PoisonFrames = 30;
inline constexpr std::size_t PlanCap = 65536;
inline constexpr std::uint64_t BatchAlignment = 256;
inline constexpr std::uint64_t BatchLimitBytes = std::uint64_t{8} << 20u;

enum class Miss : std::uint8_t {
    None,
    NoLanePlan,
    NoRecordPlan,
    RunChanged,
    Generation,
    Pipeline,
    Vertex,
    Poisoned,
    Verify,
    Ineligible,
    Count,
};

enum class Count : std::uint8_t {
    Operations,
    Replayed,
    Learned,
    Dropped,
    Poisoned,
    VerifyCompared,
    VerifyMismatches,
    RunsReplayed,
    RunsPartly,
    RunsMissed,
    Prologues,
    PrologueRanges,
    PrologueSpans,
    PrologueBytes,
    PrologueServed,
    PrologueRefused,
    Count,
};

[[nodiscard]] bool Enabled();
[[nodiscard]] std::uint32_t VerifyEvery();
[[nodiscard]] bool VerifyFrame(std::uint64_t frame);
[[nodiscard]] std::uint64_t Frame();
void NoteFlip();

enum class Step : std::uint8_t { Pipeline, Layout, Sets, Push, Vertex, Index, Draw, Dispatch, Masked };

struct Command {
    Step step = Step::Pipeline;
    std::uint64_t handle = 0;
    std::uint32_t first = 0;
    std::uint32_t count = 0;

    bool operator==(const Command&) const = default;
};

class Sink {
public:
    virtual ~Sink() = default;
    virtual void Emit(const Command& command) = 0;
};

class Capture final : public Sink {
public:
    void Emit(const Command& command) override { commands.push_back(command); }
    void Clear() { commands.clear(); }

    std::vector<Command> commands;
};

enum class Input : std::uint8_t { Epoch, Heap, Count };

using Generations = std::array<std::uint64_t, static_cast<std::size_t>(Input::Count)>;

struct Key {
    std::uintptr_t lanePlan = 0;
    std::uint32_t queue = 0;
    std::uint32_t ordinal = 0;
    std::uint32_t position = 0;

    bool operator==(const Key&) const = default;
};

struct KeyHash {
    std::size_t operator()(const Key& key) const noexcept;
};

struct StreamRange {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;

    bool operator==(const StreamRange&) const = default;
};

struct Plan {
    Key key;
    std::weak_ptr<const void> lanePlan;
    bool dispatch = false;
    std::vector<Command> commands;
    Generations generations{};
    std::shared_ptr<void> pipeline;
    std::weak_ptr<void> drawPipeline;
    std::shared_ptr<const void> vertexInput;
    std::uint64_t pipelineHash = 0;
    std::uint64_t mainLayout = 0;
    std::uint64_t fragmentLayout = 0;
    std::uint64_t vertexHash = 0;
    std::shared_ptr<const void> masked;
    std::uint64_t learned = 0;
    std::uint64_t used = 0;
};

[[nodiscard]] bool Live(const Plan& plan);
[[nodiscard]] Miss Check(const Plan& plan, const Generations& now);
[[nodiscard]] const char* Difference(std::span<const Command> learned, std::span<const Command> emitted);
void Emit(const Plan& plan, Sink& sink);

class Store {
public:
    [[nodiscard]] Plan* Find(const Key& key, std::uint64_t frame);
    [[nodiscard]] bool Poisoned(const Key& key, std::uint64_t frame) const;
    Plan& Learn(Plan plan, std::uint64_t frame);
    void Poison(const Key& key, std::uint64_t frame);
    std::size_t EndFrame(std::uint64_t frame);
    void Clear();
    [[nodiscard]] std::size_t Size() const;

private:
    struct Entry {
        std::optional<Plan> plan;
        std::uint64_t poisonedUntil = 0;
    };

    std::unordered_map<Key, Entry, KeyHash> entries;
    std::size_t live = 0;
};

[[nodiscard]] Store& Shared();

class Runs {
public:
    struct Place {
        bool matches = false;
        bool starts = false;
    };

    Place Note(std::uint32_t queue, std::uint64_t run, std::uint32_t ordinal, std::uint32_t position, std::uint64_t key);
    void Outcome(std::uint32_t queue, Miss miss);
    void Close();

private:
    struct Queue {
        std::vector<std::vector<std::uint64_t>> previous;
        std::vector<std::vector<std::uint64_t>> current;
        std::uint64_t run = ~std::uint64_t{0};
        std::uint32_t ordinal = 0;
        bool open = false;
        bool broken = false;
        std::uint32_t work = 0;
        std::uint32_t replayed = 0;
        Miss first = Miss::None;
    };

    void close(Queue& queue);

    std::unordered_map<std::uint32_t, Queue> queues;
};

[[nodiscard]] Runs& SharedRuns();

struct Batch {
    std::vector<StreamRange> spans;
    std::vector<std::uint64_t> offsets;
    std::uint64_t bytes = 0;
    std::size_t ranges = 0;
};

[[nodiscard]] Batch PlanBatch(std::vector<StreamRange> ranges, std::uint64_t alignment = BatchAlignment);
[[nodiscard]] std::optional<std::uint64_t> Locate(const Batch& batch, std::uint64_t address, std::uint64_t bytes);

struct NoteRange {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    std::uintptr_t owner = 0;
    const char* source = nullptr;

    bool operator==(const NoteRange&) const = default;
};

void MergeNotes(std::vector<NoteRange>& notes);
[[nodiscard]] bool Overlaps(std::span<const NoteRange> notes, std::uint64_t address, std::uint64_t bytes);

void Note(Count count, std::uint64_t amount = 1);
void NoteMiss(Miss miss);
[[nodiscard]] std::uint64_t Counted(Count count);
[[nodiscard]] std::uint64_t Counted(Miss miss);
[[nodiscard]] std::string_view MissName(Miss miss);
[[nodiscard]] std::string CensusLine();
void ResetCounts();

}

#endif
