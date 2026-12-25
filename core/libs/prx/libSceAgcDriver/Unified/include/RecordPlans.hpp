#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDPLANS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDPLANS_HPP

#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::RecordPlans {

inline constexpr std::uint64_t IdleFrames = 120;
inline constexpr std::uint64_t PoisonFrames = 30;
inline constexpr std::size_t PlanCap = 65536;
inline constexpr std::size_t PrefixCap = 65536;
inline constexpr std::uint64_t BatchAlignment = 256;
inline constexpr std::uint64_t BatchLimitBytes = std::uint64_t{8} << 20u;
inline constexpr std::size_t RunNoteOperations = 64;
inline constexpr std::uint64_t CopyHashBytes = 4096;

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
    Records,
    RunCheck,
    Targets,
    IndirectClass,
    Count,
};

enum class Kind : std::uint8_t { Draw, Dispatch, Count };
enum class Hit : std::uint8_t { Full, Partial, Miss, Count };
enum class Flush : std::uint8_t { RunEnd, Fallback, Reader, Images, Records, Partial, PassFeedback, Limit, Frame, Idle, Count };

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
    RunOperations,
    RunLength1,
    RunLength4,
    RunLength16,
    RunLength64,
    RunLengthMore,
    NotesNoted,
    NotesFlushed,
    NotesImmediate,
    Epilogues,
    PassesChecked,
    PassDraws,
    PassInputsChanged,
    RunsMatchedContent,
    RunsMatchedOrdinal,
    PrefixMisses,
    Count,
};

[[nodiscard]] bool Enabled();
[[nodiscard]] bool TapeEnabled();
[[nodiscard]] bool RunNotesEnabled();
[[nodiscard]] bool PlansByContentEnabled();
[[nodiscard]] std::uint64_t TapeEpoch();
void BumpTapeEpoch();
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
    std::uint64_t prefix = 0;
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

struct RunStamp {
    std::uintptr_t heap = 0;
    std::uint64_t tapeEpoch = 0;
    std::uint64_t mapRetireEpoch = 0;
    std::uint64_t depthGeneration = 0;
    std::uint64_t removals = 0;
    std::uint64_t residencyFrame = 0;
    std::uint64_t consumeEpoch = 0;
    std::uint64_t allocations = 0;
    bool diagnostics = false;

    bool operator==(const RunStamp&) const = default;
};

enum class RunCheck : std::uint8_t { None, Diagnostics, Heap, TapeEpoch, Count };

[[nodiscard]] RunCheck CheckRun(const RunStamp& learned, const RunStamp& now);
[[nodiscard]] bool KnownPathsCurrent(const RunStamp& learned, const RunStamp& now);
[[nodiscard]] bool RunCut(const RunStamp& opened, const RunStamp& now);
[[nodiscard]] std::string_view RunCheckName(RunCheck check);
void NoteRunCheck(RunCheck check);
[[nodiscard]] std::uint64_t Counted(RunCheck check);

struct LearnedRecord {
    std::weak_ptr<Images::Surface> record;
    std::uint64_t generation = 0;
};

[[nodiscard]] bool RecordsCurrent(std::span<const LearnedRecord> records);

enum class Field : std::uint8_t { Pre, Layout, Pipeline, Sets, Push, Known, Copies, Barrier, Dispatch, Notes, Records, Keep, Slots, Targets, RenderPass, Pass, Vertex, Index, Draw, Count };

struct Decision {
    Field field = Field::Pre;
    std::uint32_t index = 0;
    std::uint64_t value = 0;

    bool operator==(const Decision&) const = default;
};

class Decisions {
public:
    void Add(Field field, std::uint32_t index, std::uint64_t value);
    void Cover(Field field);
    [[nodiscard]] bool Covers(Field field) const;
    void Clear();
    [[nodiscard]] std::size_t Size() const { return items.size(); }

    std::vector<Decision> items;
    std::uint32_t mask = 0;
};

[[nodiscard]] std::string_view FieldName(Field field);
[[nodiscard]] const char* Compare(const Decisions& predicted, const Decisions& actual);
[[nodiscard]] std::uint64_t BytesValue(std::span<const std::byte> bytes);
[[nodiscard]] std::uint64_t SpanValue(std::uint64_t address, std::uint64_t bytes);
[[nodiscard]] std::uint64_t MirrorValue(std::uint64_t guestAddress);

struct TargetFact {
    std::uint32_t format = 0;
    std::uint32_t samples = 0;
    std::uint32_t viewClass = 0;
    bool metadata = false;

    bool operator==(const TargetFact&) const = default;
};

struct PassFacts {
    std::vector<TargetFact> colors;
    bool hasDepth = false;
    TargetFact depth;
    std::uint64_t shape = 0;

    bool operator==(const PassFacts&) const = default;
};

enum class PassCheck : std::uint8_t { None, Slots, Format, Samples, ViewClass, Shape, Metadata, Count };

[[nodiscard]] std::uint64_t FactsValue(const PassFacts& facts);
[[nodiscard]] PassCheck CheckPass(const PassFacts& learned, const PassFacts& now);
[[nodiscard]] std::string_view PassCheckName(PassCheck check);

enum class Indirect : std::uint8_t { None, Snapshot, Prepatched, Patched, Mirror, Count, Mesh };

inline constexpr std::size_t IndirectClasses = static_cast<std::size_t>(Indirect::Mesh) + 1u;

[[nodiscard]] bool IndirectTapeEnabled();
[[nodiscard]] bool PreciseTapeChecksEnabled();
[[nodiscard]] bool TapesIndirect(Indirect indirect, bool gpuWritten = IndirectTapeEnabled());
[[nodiscard]] std::string_view IndirectName(Indirect indirect);

struct IndirectRules {
    Indirect indirect = Indirect::None;
    bool indexed = false;
    bool checked = false;
    std::uint32_t recordBytes = 0;
    std::uint32_t stride = 0;
    bool vertexConstant = false;
    bool instanceConstant = false;

    bool operator==(const IndirectRules&) const = default;
    [[nodiscard]] std::uint64_t Value() const;
};

enum class IndirectCheck : std::uint8_t { Holds, Class, Rules };

[[nodiscard]] IndirectCheck CheckIndirect(const IndirectRules& learned, const IndirectRules& now);
void NoteIndirect(Indirect indirect, Hit hit, Miss miss = Miss::None);
[[nodiscard]] std::uint64_t CountedIndirect(Indirect indirect, Hit hit);
[[nodiscard]] std::uint64_t CountedIndirectIneligible(Indirect indirect);

struct PassInputs {
    bool merges = false;
    bool complete = false;
    bool feedback = false;
    bool storesImages = false;
    bool argumentPatch = false;
    bool meshPatch = false;
    bool indirectProbe = false;
    bool indirect = false;
    bool snapshot = false;
    bool indirectCount = false;
    bool depth = false;
    Indirect indirectClass = Indirect::None;

    bool operator==(const PassInputs&) const = default;
    [[nodiscard]] std::uint64_t Value() const;
};

struct PassDecision {
    bool forced = false;
    bool fenced = false;
    bool snapshot = false;
    Indirect indirect = Indirect::None;

    bool operator==(const PassDecision&) const = default;
    [[nodiscard]] std::uint64_t Value() const;
};

[[nodiscard]] PassDecision DecidePass(const PassInputs& inputs, bool continueIndirect);

[[nodiscard]] bool EmitEnabled();

inline constexpr std::size_t EmitOperands = 96;

enum class Op : std::uint8_t { Pass, Pipeline, Sets, Push, Vertex, Index, Draw, DrawIndexed, DrawIndirect, DrawIndexedIndirect, Dispatch, DispatchIndirect, ArgumentPatch, Count };
enum class Source : std::uint8_t { Plan, Batch, Patched };

struct Operand {
    Source source = Source::Plan;
    std::uint16_t slot = 0;
    std::uint64_t value = 0;

    bool operator==(const Operand&) const = default;
};

struct Encoded {
    Op op = Op::Pass;
    std::uint32_t first = 0;
    std::uint32_t count = 0;

    bool operator==(const Encoded&) const = default;
};

struct Issued {
    Op op = Op::Pass;
    std::span<const std::uint64_t> values;
    std::span<const std::byte> bytes;
};

class CommandSink {
public:
    virtual ~CommandSink() = default;
    virtual bool Issue(const Issued& command) = 0;
};

template <typename TIssue>
class FunctionSink final : public CommandSink {
public:
    explicit FunctionSink(TIssue issue) : issue(std::move(issue)) {}
    bool Issue(const Issued& command) override { return issue(command); }

private:
    TIssue issue;
};

class CommandList {
public:
    void Clear();
    bool Add(Op op, std::span<const Operand> operands);
    [[nodiscard]] bool Empty() const { return commands.empty(); }
    [[nodiscard]] std::size_t Size() const { return commands.size(); }
    [[nodiscard]] std::uint32_t BatchSlots() const;
    [[nodiscard]] std::uint32_t PatchSlots() const;
    [[nodiscard]] bool Uses(Op op) const;
    [[nodiscard]] std::size_t Leading(Op op) const;
    [[nodiscard]] std::span<const Operand> OperandsOf(const Encoded& command) const;

    std::vector<Encoded> commands;
    std::vector<Operand> operands;
};

struct EmitValues {
    std::span<const std::uint64_t> batch;
    std::span<const std::uint64_t> patch;
    std::span<const std::byte> bytes;
};

enum class EmitStop : std::uint8_t { None, Empty, Batch, Patch, Sink };

[[nodiscard]] EmitStop EmitList(const CommandList& list, const EmitValues& values, CommandSink& sink, std::size_t first = 0, std::size_t end = ~std::size_t{0});

class IssuedLog final : public CommandSink {
public:
    struct Entry {
        Op op = Op::Pass;
        std::uint32_t first = 0;
        std::uint32_t count = 0;
        std::uint64_t bytes = 0;

        bool operator==(const Entry&) const = default;
    };

    bool Issue(const Issued& command) override;
    void Clear();

    std::vector<Entry> entries;
    std::vector<std::uint64_t> values;
};

[[nodiscard]] std::string_view OpName(Op op);
[[nodiscard]] const char* DifferenceIn(const IssuedLog& expected, const IssuedLog& actual);

enum class KnownPath : std::uint8_t { Zero, Copied, Stream, Owned, Mapped, WriteMirror, Refused, Count };

struct KnownNow {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    bool written = false;
    bool stream = false;
    bool noGpuOwned = false;
    bool gpuPending = false;
    std::uint64_t copyLimit = 0;
    std::uint64_t streamLimit = 0;
};

enum class KnownReplay : std::uint8_t { Zero, Copy, Stream, Derive };

[[nodiscard]] KnownReplay ReplayKnown(KnownPath learned, const KnownNow& now);
[[nodiscard]] std::string_view KnownPathName(KnownPath path);

struct KnownWord {
    std::uint32_t dword = 0;
    std::uint64_t device = 0;
    std::uint64_t bytes = 0;
};

void PatchKnownWords(std::span<std::byte> block, std::span<const KnownWord> known);

struct InputNow {
    std::uint64_t bytes = 0;
    bool stream = false;
    bool noGpuOwned = false;
    bool gpuPending = false;
    bool gpuWritten = false;
    std::uint64_t copyLimit = 0;
};

[[nodiscard]] bool ReplaysInput(std::uint64_t learnedClass, std::uint64_t writtenClass, const InputNow& now);

enum class EmitMiss : std::uint8_t { None, NoList, Records, Objects, StaticSet, InputClass, KnownPath, RingFull, Pass, List, Count };
enum class Piece : std::uint8_t { Known, Input, Images, Indirect, Count };

struct EmitState {
    bool listLearned = true;
    bool recordsCurrent = true;
    bool objectsLive = true;
    bool staticSetCurrent = true;
    bool inputClassesHold = true;
    bool knownPathsHold = true;
    bool ringSpace = true;
    bool passInputsHold = true;
};

[[nodiscard]] EmitMiss CheckEmit(const EmitState& state);
[[nodiscard]] std::string_view EmitMissName(EmitMiss miss);
[[nodiscard]] std::string_view PieceName(Piece piece);
void NoteEmit(Kind kind);
void NoteEmitMiss(EmitMiss miss);
void NoteDerived(Piece piece);
[[nodiscard]] std::uint64_t CountedEmit(Kind kind);
[[nodiscard]] std::uint64_t Counted(EmitMiss miss);
[[nodiscard]] std::uint64_t Counted(Piece piece);

inline constexpr std::uint8_t SetPageTable = 1;
inline constexpr std::uint8_t SetFault = 2;
inline constexpr std::uint8_t SetTableMap = 4;

struct LearnedSet {
    std::uint64_t set = 0;
    std::uint64_t ring = 0;
    std::uint64_t pageTable = 0;
    std::uint64_t fault = 0;
    std::uint64_t epoch = 0;
    std::uint8_t flags = 0;
    std::uint64_t tableMapBuffer = 0;
    std::uint64_t tableMapEpoch = 0;
};

[[nodiscard]] bool LearnedSetCurrent(const LearnedSet& learned, const LearnedSet& now);

struct Plan {
    Key key;
    std::weak_ptr<const void> lanePlan;
    bool dispatch = false;
    std::vector<Command> commands;
    Generations generations{};
    std::shared_ptr<void> pipeline;
    std::weak_ptr<void> drawPipeline;
    std::shared_ptr<const void> vertexInput;
    std::array<std::uint8_t, 16> vertexAlignments{};
    std::uint8_t vertexAlignmentCount = 0;
    bool vertexAlignmentsValid = false;
    std::uint32_t vertexZeroNullMask = 0;
    std::uint64_t vertexFormatKey = 0;
    std::uint64_t pipelineHash = 0;
    std::uint64_t mainLayout = 0;
    std::uint64_t fragmentLayout = 0;
    std::uint64_t vertexHash = 0;
    std::shared_ptr<const void> masked;
    std::uint64_t learned = 0;
    std::uint64_t used = 0;
    bool taped = false;
    RunStamp stamp;
    std::vector<LearnedRecord> records;
    Decisions decisions;
    std::uint32_t fixedKeeps = 0;
    std::uint64_t keptSerial = ~std::uint64_t{0};
    std::uintptr_t keptHandle = 0;
    PassFacts targets;
    std::uint64_t targetsValue = 0;
    std::uint64_t keyShape = 0;
    PassInputs passInputs;
    PassDecision pass;
    IndirectRules indirect;
    CommandList list;
    std::uint64_t emitShape = 0;
    std::vector<std::pair<std::uint32_t, KnownPath>> knownPaths;
    std::array<LearnedSet, 2> learnedSets{};
};

[[nodiscard]] std::optional<KnownPath> LearnedKnownPath(const Plan& plan, std::uint32_t index);

[[nodiscard]] bool Live(const Plan& plan);
[[nodiscard]] Miss Check(const Plan& plan, const Generations& now);
[[nodiscard]] Miss Admit(const Plan* plan, bool dispatch, bool runMatches, bool byContent, const Generations& now);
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
        std::uint64_t prefix = 0;
    };

    explicit Runs(bool byContent = PlansByContentEnabled());
    Place Note(std::uint32_t queue, std::uint64_t run, std::uint32_t ordinal, std::uint32_t position, std::uint64_t key);
    void Outcome(std::uint32_t queue, Miss miss);
    void Close();

private:
    struct PrefixSet {
        std::vector<std::uint64_t> slots;
        std::size_t count = 0;

        void Clear() {
            if (count != 0u) {
                std::fill(slots.begin(), slots.end(), std::uint64_t{0});
                count = 0;
            }
        }
        [[nodiscard]] std::size_t Size() const { return count; }
        [[nodiscard]] bool Contains(std::uint64_t key) const {
            if (count == 0u || slots.empty()) return false;
            const auto k = key == 0u ? 1u : key;
            const auto mask = slots.size() - 1u;
            auto idx = static_cast<std::size_t>(k) & mask;
            while (true) {
                const auto cur = slots[idx];
                if (cur == k) return true;
                if (cur == 0u) return false;
                idx = (idx + 1u) & mask;
            }
        }
        void Insert(std::uint64_t key) {
            const auto k = key == 0u ? 1u : key;
            if (slots.empty() || (count + 1u) * 2u > slots.size()) {
                const auto nextCap = slots.empty() ? std::size_t{4096} : slots.size() * 2u;
                std::vector<std::uint64_t> next(nextCap, 0u);
                const auto mask = nextCap - 1u;
                for (const auto existing : slots) {
                    if (existing == 0u) continue;
                    auto idx = static_cast<std::size_t>(existing) & mask;
                    while (next[idx] != 0u) idx = (idx + 1u) & mask;
                    next[idx] = existing;
                }
                slots.swap(next);
            }
            const auto mask = slots.size() - 1u;
            auto idx = static_cast<std::size_t>(k) & mask;
            while (true) {
                const auto cur = slots[idx];
                if (cur == k) return;
                if (cur == 0u) {
                    slots[idx] = k;
                    ++count;
                    return;
                }
                idx = (idx + 1u) & mask;
            }
        }
    };

    struct Queue {
        std::vector<std::vector<std::uint64_t>> previous;
        std::vector<std::vector<std::uint64_t>> current;
        PrefixSet previousPrefixes;
        PrefixSet currentPrefixes;
        std::uint64_t run = ~std::uint64_t{0};
        std::uint64_t prefix = 0;
        std::uint32_t ordinal = 0;
        bool open = false;
        bool broken = false;
        bool ordinalBroken = false;
        std::uint32_t work = 0;
        std::uint32_t replayed = 0;
        Miss first = Miss::None;
    };

    void close(Queue& queue);

    bool byContent = true;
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
[[nodiscard]] std::uint64_t NotesValue(std::vector<NoteRange> notes);

class RunNotes {
public:
    void Open(std::uint32_t queue, std::uint64_t run);
    [[nodiscard]] bool SameRun(std::uint32_t queue, std::uint64_t run) const { return opened && queue == openQueue && run == openRun; }
    void Add(std::uint64_t begin, std::uint64_t end, std::uintptr_t owner, const char* source);
    void NoteOperation() { ++operations; }
    [[nodiscard]] std::size_t Operations() const { return operations; }
    [[nodiscard]] bool Pending() const { return !notes.empty(); }
    [[nodiscard]] bool Touches(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool TouchesAny(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const;
    std::size_t Drain(Flush cause, Events::ChangeLog& log);
    [[nodiscard]] std::span<const NoteRange> Held() const { return notes; }

private:
    static constexpr std::size_t FilterBits = 4096;
    static std::size_t filterOf(std::uint64_t block) { return static_cast<std::size_t>((block * 0x9e3779b97f4a7c15ull) >> 52u) & (FilterBits - 1u); }

    std::vector<NoteRange> notes;
    std::array<std::uint64_t, FilterBits / 64u> filter{};
    std::uint64_t firstBlock = ~std::uint64_t{0};
    std::uint64_t lastBlock = 0;
    std::uint32_t openQueue = 0;
    std::uint64_t openRun = 0;
    bool opened = false;
    std::size_t operations = 0;
};

class SpanIndex {
public:
    void Assign(std::vector<std::pair<std::uint64_t, std::uint64_t>> spans);
    [[nodiscard]] bool Overlaps(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] bool Empty() const { return begins.empty(); }

private:
    std::vector<std::uint64_t> begins;
    std::vector<std::uint64_t> ends;
    std::vector<std::uint64_t> reach;
};

using GuestRanges = std::span<const std::pair<std::uint64_t, std::uint64_t>>;

[[nodiscard]] bool PreClear(const Images::SurfaceTable& table, const SpanIndex& depth, GuestRanges readers, GuestRanges writers);
[[nodiscard]] std::uint64_t DispatchValue(bool indirect, const std::array<std::uint32_t, 3>& groups);

struct DispatchPatch {
    bool preClear = false;
    std::uint64_t dispatch = 0;
    bool knownPredicted = false;
    GuestRanges known;
    std::uint32_t keeps = 0;
    std::uint64_t records = 0;
    std::uint64_t notes = 0;
};

void PredictDispatch(const Decisions& learned, const DispatchPatch& patch, Decisions& out);

[[nodiscard]] std::uint64_t DrawValue(bool indexed, bool indirect, std::uint32_t indexSize, std::uint32_t count, std::uint32_t instances, std::uint32_t firstVertex, std::uint32_t firstInstance);

struct KnownSpan {
    std::uint32_t index = 0;
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
};

struct DrawPatch {
    bool preClear = false;
    std::uint64_t draw = 0;
    bool knownPredicted = false;
    std::span<const KnownSpan> known;
    std::uint32_t keeps = 0;
    std::uint64_t records = 0;
    std::uint64_t notes = 0;
    bool renderPassPredicted = false;
    std::uint64_t renderPass = 0;
};

void PredictDraw(const Decisions& learned, const DrawPatch& patch, Decisions& out);

struct OperationReads {
    GuestRanges readers;
    GuestRanges writers;
    GuestRanges decode;
    GuestRanges known;
    GuestRanges inputs;
};

[[nodiscard]] bool ReadsPending(const RunNotes& notes, const OperationReads& reads);
[[nodiscard]] bool PassFeedback(bool passOpen, std::span<const std::pair<std::uint64_t, std::uint64_t>> reads, std::span<const std::pair<std::uint64_t, std::uint64_t>> targets);
[[nodiscard]] bool TargetsClear(const Images::SurfaceTable& table, GuestRanges targets, std::span<const Images::Surface* const> own);

struct PassId {
    std::uint64_t recorder = 0;
    std::uint64_t generation = 0;
    std::uint64_t serial = 0;
    std::uint64_t retirements = 0;
    std::uint64_t depthGeneration = 0;
    std::uint64_t depthReleases = 0;

    bool operator==(const PassId&) const = default;
};

class PassTargets {
public:
    void Open(const PassId& id, PassFacts resolved);
    void Follow(const PassId& id);
    void Close();
    [[nodiscard]] bool IsOpen() const { return opened; }
    [[nodiscard]] bool Current(const PassId& id) const { return opened && id == current; }
    [[nodiscard]] const PassFacts& Facts() const { return facts; }
    [[nodiscard]] std::uint64_t Value() const { return value; }
    PassCheck Check(const PassFacts& learned, std::uint64_t learnedValue);
    void Seed(std::uint64_t learnedValue, PassCheck result);
    [[nodiscard]] std::optional<std::uint64_t> Key(std::uint64_t shape) const;
    void RememberKey(std::uint64_t shape, std::uint64_t key);
    [[nodiscard]] std::shared_ptr<void> Framebuffer(std::uintptr_t pipeline, std::uint64_t extent) const;
    void RememberFramebuffer(std::uintptr_t pipeline, std::uint64_t extent, std::shared_ptr<void> framebuffer);
    [[nodiscard]] bool TargetsClearFor(const Images::SurfaceTable& table, GuestRanges targets, std::span<const Images::Surface* const> own);

private:
    struct Checked {
        std::uint64_t value = 0;
        PassCheck result = PassCheck::None;
    };
    struct KeyEntry {
        std::uint64_t shape = 0;
        std::uint64_t key = 0;
    };
    struct FramebufferEntry {
        std::uintptr_t pipeline = 0;
        std::uint64_t extent = 0;
        std::shared_ptr<void> framebuffer;
    };
    static constexpr std::size_t CacheEntries = 16;

    PassId current;
    bool opened = false;
    PassFacts facts;
    std::uint64_t value = 0;
    std::vector<Checked> checked;
    bool counted = false;
    bool failed = false;
    std::vector<KeyEntry> keys;
    std::vector<FramebufferEntry> framebuffers;
    bool clearKnown = false;
    bool clear = false;
    std::uint64_t clearCreations = 0;
    std::uint64_t clearRetirements = 0;
};

void NotePassCheck(PassCheck result);
[[nodiscard]] std::uint64_t Counted(PassCheck check);

void NoteHit(Kind kind, Hit hit, Miss miss = Miss::None);
void NoteFlush(Flush cause);
[[nodiscard]] std::uint64_t Counted(Kind kind, Hit hit);
[[nodiscard]] std::uint64_t Counted(Flush cause);
[[nodiscard]] std::string_view FlushName(Flush cause);

void Note(Count count, std::uint64_t amount = 1);
void NoteMiss(Miss miss);
[[nodiscard]] std::uint64_t Counted(Count count);
[[nodiscard]] std::uint64_t Counted(Miss miss);
[[nodiscard]] std::string_view MissName(Miss miss);
[[nodiscard]] std::string CensusLine();
void ResetCounts();

}

#endif
