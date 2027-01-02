#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_DRAWPACKS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_DRAWPACKS_HPP

#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawChain.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/Touches.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::DrawPacks {

[[nodiscard]] DrawChain::Mode Chosen();
[[nodiscard]] std::uint32_t CompareEvery();

inline constexpr std::uint32_t NoPlace = ~std::uint32_t{0};
inline constexpr std::uint64_t Page = DrawChain::CheckedRanges::Page;
inline constexpr std::uint64_t CopyLimitBytes = 65536;
inline constexpr std::uint64_t DirectCopyLimitBytes = 4096;
inline constexpr std::uint32_t KnownWords = 3;
inline constexpr std::size_t MaxStages = 4;
inline constexpr std::size_t MaxVertexBuffers = 32;
inline constexpr std::size_t SetBlocks = 8;
inline constexpr std::size_t MaxKnown = 64;
inline constexpr std::size_t MaxWrites = 8;
inline constexpr std::size_t PushBytes = 256;
inline constexpr std::size_t DrawDataBytes = 8192;

struct BlockPlace {
    std::uint32_t at = 0;
    std::uint8_t set = 0;
    std::uint8_t slot = 0;
};

struct StagePlace {
    std::uint32_t slots = NoPlace;
    std::uint32_t slotBytes = 0;
    std::array<std::uint32_t, 2> known{NoPlace, NoPlace};
};

enum class Unfit : std::uint8_t {
    None,
    Program,
    Push,
    Words,
    Bindings,
};

struct Layout {
    Unfit unfit = Unfit::None;
    std::uint32_t pushBytes = 0;
    std::uint32_t wordsBegin = 0;
    std::uint32_t wordBytes = 0;
    std::uint32_t blockCount = 0;
    std::uint64_t key = 0;
    std::array<BlockPlace, 2 * SetBlocks> blocks{};
    std::array<StagePlace, MaxStages> stages{};

    [[nodiscard]] std::uint32_t Bytes() const { return wordsBegin + wordBytes; }
};

[[nodiscard]] bool LayOut(const Resolve::ResolvedDraw& draw, std::uint64_t alignment, Layout& out);
void FillWords(const Resolve::ResolvedDraw& draw, const Layout& layout, std::span<std::byte> out);

struct Chunk {
    std::span<std::byte> bytes;
    std::uint64_t device = 0;
    std::uint64_t generation = 0;
    std::uint32_t index = 0;
};

class Arena {
public:
    static constexpr std::size_t ChunkBytes = std::size_t{256} << 10u;
    static constexpr std::size_t MaxChunks = 256;

    struct Facts {
        std::uint64_t generation = 0;
        std::uint64_t alignment = 0;
        std::uint64_t zero = 0;
    };

    struct alignas(64) Seat {
        std::atomic<bool> busy{false};
    };

    class Visit {
    public:
        explicit Visit(Seat& seat) : seat(seat) { seat.busy.store(true, std::memory_order_seq_cst); }
        ~Visit() { seat.busy.store(false, std::memory_order_release); }
        Visit(const Visit&) = delete;
        Visit& operator=(const Visit&) = delete;

    private:
        Seat& seat;
    };

    static Arena& Get();
    void Attach(std::shared_ptr<void> owner, std::span<std::byte> bytes, std::uint64_t device, std::uint64_t alignment, std::uint64_t zero);
    void Detach();
    [[nodiscard]] std::shared_ptr<Seat> Join();
    void Leave(const std::shared_ptr<Seat>& seat);
    [[nodiscard]] std::uint64_t Generation() const { return generation.load(std::memory_order_seq_cst); }
    [[nodiscard]] Facts Current() const;
    [[nodiscard]] std::shared_ptr<const Chunk> Take();
    [[nodiscard]] std::size_t Free() const;
    [[nodiscard]] std::size_t Lowest() const;

private:
    void release(const Chunk& chunk);

    mutable SrwMutex mutex;
    std::atomic<std::uint64_t> generation{0};
    std::atomic<std::uint64_t> factsAlignment{0};
    std::atomic<std::uint64_t> factsZero{0};
    std::vector<std::shared_ptr<Seat>> seats;
    Facts facts;
    std::shared_ptr<void> held;
    std::span<std::byte> room;
    std::uint64_t base = 0;
    std::uint64_t generations = 0;
    std::vector<std::uint32_t> spare;
    std::size_t lowest = 0;
};

struct Span {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
};

struct Read {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    DrawChain::Level level = DrawChain::Level::Ordered;
    bool decode = false;
};

struct Run {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    bool reads = false;
    bool settles = false;
    bool decodes = false;

    [[nodiscard]] bool SameKind(const Run& other) const { return reads == other.reads && settles == other.settles && decodes == other.decodes; }
};

struct Constant {
    std::uint64_t address = 0;
    std::uint64_t device = 0;
    std::uint32_t bytes = 0;
    bool owned = false;
    std::uint8_t pageRefsCount = 0;
    std::uint16_t pageRefsBegin = 0;
};

struct Input {
    std::uint32_t span = 0;
    std::uint32_t offset = 0;
};

struct InputSpan {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    bool vertex = false;
    bool aliased = false;
};

struct KnownWord {
    std::uint32_t at = 0;
    std::uint32_t constant = 0;
};

struct Written {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    Span noted;
    std::array<std::uint32_t, 2> at{NoPlace, NoPlace};
};

struct Draw {
    std::uint32_t spansEnd = 0;
    std::uint32_t readsEnd = 0;
    std::uint32_t pagesEnd = 0;
    std::uint32_t constantsEnd = 0;
    std::uint32_t chunksEnd = 0;
    std::uint32_t runsEnd = 0;
    std::uint32_t readRunsEnd = 0;
    std::uint32_t inputsBegin = 0;
    std::uint32_t knownBegin = 0;
    std::uint32_t copiedBegin = 0;
    std::uint32_t knownEnd = 0;
    std::uint32_t dataBegin = 0;
    std::uint32_t pushBytes = 0;
    std::uint32_t wordBytes = 0;
    std::uint64_t layout = 0;
    std::uint64_t computeShape = 0;
    std::uint32_t step = 0;
    std::uint8_t vertexCount = 0;
    bool indexed = false;
    bool decodes = false;
    std::uint8_t writesBegin = 0;
    std::uint8_t writesEnd = 0;
    std::uint8_t writtenBegin = 0;
    std::uint8_t writtenEnd = 0;
};

struct Call {
    std::uint32_t count = 0;
    std::uint32_t instances = 0;
    std::uint32_t firstVertex = 0;
    std::uint32_t firstInstance = 0;
    std::uint32_t indexSize = 0;
    std::uint32_t position = 0;
    std::uint64_t run = 0;
    std::uint64_t key = 0;
    bool plain = false;
    bool follows = false;
    bool writtenPlain = false;
};

using GuestRange = std::pair<std::uint64_t, std::uint64_t>;

struct Answer {
    std::uint64_t settled = 0;
    std::uint32_t openRunsEnd = 0;
    bool leavesInputs = false;
    bool leavesConstants = false;
    bool hasSmallPlacedInputs = false;
    bool hasSmallPlacedConstants = false;
};

struct Pack {
    static constexpr std::size_t Draws = 32;
    static constexpr std::size_t Spans = 384;
    static constexpr std::size_t Reads = 1024;
    static constexpr std::size_t Pages = 256;
    static constexpr std::size_t ConstantPages = 3072;
    static constexpr std::size_t Constants = 1024;
    static constexpr std::size_t Runs = 1536;
    static constexpr std::size_t Inputs = Draws * (MaxVertexBuffers + 1);
    static constexpr std::size_t Known = 1536;
    static constexpr std::size_t Writes = 96;
    static constexpr std::size_t DataBytes = std::size_t{96} << 10u;
    static constexpr std::size_t Chunks = 8;
    using ReadBits = std::array<std::uint64_t, Reads / 64>;

    std::uint64_t id = 0;
    std::uint64_t arena = 0;
    std::uint64_t stamp = 0;
    std::uint64_t epoch = 0;
    std::uint64_t allocations = 0;
    std::atomic<std::uint32_t> ready{0};
    std::array<Draw, Draws> draws;
    std::array<Call, Draws> calls;
    std::array<ReadBits, Draws> readBits;
    std::array<std::shared_ptr<const Chunk>, Chunks> chunks;
    std::array<InputSpan, Spans> spans;
    std::array<Read, Reads> reads;
    std::array<Span, Pages> pages;
    std::array<std::uint8_t, ConstantPages> constantPages;
    std::array<std::atomic<std::uint64_t>, Pages / 64> copiedUnquiet{};
    std::array<std::atomic<std::uint64_t>, Constants / 64> unquietConstants{};
    std::array<Constant, Constants> constants;
    std::array<Run, Runs> runs;
    std::array<GuestRange, Runs> ranges;
    std::array<GuestRange, Runs> readRuns;
    std::array<Input, Inputs> inputs;
    std::array<KnownWord, Known> known;
    std::array<Span, Writes> writes;
    std::array<Written, Writes> written;
    std::atomic<std::uint64_t> answered{0};
    std::uint64_t removals = 0;
    std::array<Answer, Draws> answers;
    std::array<std::uint16_t, Runs> openRuns;
    std::array<DrawChain::Served, Spans> served;
    std::array<std::uint64_t, Constants> places;
    alignas(64) std::array<std::byte, DataBytes> data;
};

[[nodiscard]] bool TouchedBy(const Pack& pack, std::uint32_t draws, std::span<const std::pair<std::uint64_t, std::uint64_t>> changes);

struct Reference {
    std::shared_ptr<const Pack> pack;
    std::uint32_t index = 0;

    explicit operator bool() const { return pack != nullptr; }
};

enum class Refusal : std::uint8_t {
    None,
    Off,
    Incomplete,
    Indirect,
    Writes,
    EmptyWrites,
    UnnotedWrites,
    Inputs,
    Known,
    Words,
    PushWords,
    ManyWords,
    OtherBindings,
    Size,
    Count,
};

[[nodiscard]] std::string_view RefusalName(Refusal refusal);

enum class Unanswered : std::uint8_t { Aliased, Removals, Count };
[[nodiscard]] std::string_view UnansweredName(Unanswered why);

struct Memory {
    bool (*plain)(std::uint64_t address, std::uint64_t bytes) = nullptr;
    std::uint64_t (*changes)() = nullptr;
    bool (*aliased)(std::uint64_t address, std::uint64_t bytes) = nullptr;
    std::uint64_t (*epoch)() = nullptr;
    std::uint64_t (*settled)(std::uint64_t address, std::uint64_t bytes, bool reads) = nullptr;
    bool (*mapped)(std::uint64_t address, std::uint64_t bytes) = nullptr;
    bool (*place)(std::uint64_t address, std::uint64_t bytes, DrawChain::Served& out) = nullptr;
    std::uint64_t (*removals)() = nullptr;
    bool (*quiet)(std::uint64_t address, std::uint64_t bytes) = nullptr;
    std::uint64_t (*faultEpoch)() = nullptr;
};

[[nodiscard]] const Memory& GuestMemoryView();

class Writer {
public:
    explicit Writer(Arena& arena = Arena::Get(), const Memory& memory = GuestMemoryView());
    ~Writer();
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    [[nodiscard]] Reference Add(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
    bool NoteCall(const Reference& reference, const std::shared_ptr<const Resolve::ResolvedDraw>& draw, const Pm4::DrawParameters& parameters);
    bool AnswerMemory(const Reference& reference);
    void Close();

private:
    static constexpr std::size_t PageSlots = 512;
    static constexpr std::size_t SpanSlots = 512;
    static constexpr std::size_t ConstantSlots = 1024;
    static constexpr std::size_t MaxInputs = MaxVertexBuffers + 1;
    static constexpr std::uint16_t NoRead = 0xffffu;

    struct PageEntry {
        std::uint64_t page = 0;
        std::uint32_t stamp = 0;
        std::uint16_t read = NoRead;
        std::uint8_t level = 0;
        std::uint8_t copies = 0;
        std::uint8_t place = 0;
        bool listed = false;
    };
    struct SpanEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint32_t stamp = 0;
        std::uint32_t index = 0;
        bool vertex = false;
    };
    struct ConstantEntry {
        std::uint64_t address = 0;
        std::uint32_t bytes = 0;
        std::uint32_t stamp = 0;
        std::uint32_t index = 0;
        std::uint16_t read = NoRead;
        bool owned = false;
    };
    struct LargeRead {
        Span span;
        std::uint16_t read = NoRead;
        DrawChain::Level level = DrawChain::Level::Ordered;
    };
    struct Wanted {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint32_t span = 0;
    };

    [[nodiscard]] Refusal inputsOf(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
    [[nodiscard]] Refusal writesOf(const Resolve::ResolvedDraw& draw);
    [[nodiscard]] Refusal knownOf(const Resolve::ResolvedDraw& draw, std::size_t& count);
    [[nodiscard]] bool fits(const Resolve::ResolvedDraw& draw, std::size_t many) const;
    void begin(const Resolve::ResolvedDraw& draw, std::uint64_t allocations);
    void addInputs(Draw& entry);
    std::uint16_t addRead(std::uint64_t address, std::uint64_t bytes, DrawChain::Level level, bool decode);
    void markRead(std::uint16_t read);
    void addKnown(const Resolve::ResolvedDraw& draw, Draw& entry, std::byte* words);
    void addRuns(std::uint32_t spansFrom, std::uint32_t readsFrom, std::uint32_t constantsFrom);
    [[nodiscard]] Span notedPart(std::uint64_t address, std::uint64_t bytes) const;
    [[nodiscard]] std::uint32_t constantFor(std::uint64_t address, std::uint32_t bytes, bool owned);
    [[nodiscard]] std::uint32_t spanFor(std::uint64_t first, std::uint64_t last, bool vertex);
    [[nodiscard]] bool copyable(std::uint64_t address, std::uint64_t bytes, std::uint16_t& read, std::uint16_t& refsBegin, std::uint8_t& refsCount);
    [[nodiscard]] std::uint64_t copy(std::uint64_t address, std::uint64_t bytes);
    [[nodiscard]] PageEntry& pageEntry(std::uint64_t page);
    [[nodiscard]] std::optional<Unanswered> answer(const Draw& before, const Draw& entry, Answer& out);
    void answerRuns(const Draw& before, const Draw& entry, Answer& out);
    [[nodiscard]] bool settles(std::uint64_t address, std::uint64_t bytes, bool reads, Answer& out) const;

    Arena& arena;
    const Memory& memory;
    std::shared_ptr<Arena::Seat> seat;
    Arena::Facts facts;
    std::shared_ptr<Pack> pack;
    std::shared_ptr<const Graphics::State> state;
    std::shared_ptr<const Resolve::ResolvedDraw> called;
    std::uint32_t calledAt = 0;
    std::uint64_t submission = 0;
    std::uint32_t queue = 0;
    std::shared_ptr<const Chunk> chunk;
    std::size_t chunkUsed = 0;
    std::uint32_t stamp = 0;
    std::uint32_t draws = 0;
    std::uint32_t spans = 0;
    std::uint32_t reads = 0;
    std::uint32_t pages = 0;
    std::uint32_t pagesFrom = 0;
    std::uint32_t constantPages = 0;
    std::uint32_t constants = 0;
    std::uint32_t runs = 0;
    std::uint32_t readRuns = 0;
    std::uint32_t openRuns = 0;
    std::uint32_t chunks = 0;
    std::uint32_t inputs = 0;
    std::uint32_t known = 0;
    std::uint32_t writes = 0;
    std::uint32_t written = 0;
    std::uint32_t data = 0;
    bool copied = false;
    bool full = false;
    std::uint64_t copies = 0;
    std::uint64_t copiedBytes = 0;
    std::uint64_t large = 0;
    std::uint64_t unplain = 0;
    std::uint64_t refusedCopies = 0;
    std::uint64_t answeredCount = 0;
    std::uint64_t openRunsCount = 0;
    std::uint64_t leavesInputsCount = 0;
    std::uint64_t leavesConstantsCount = 0;
    Layout layout;
    std::uint32_t wantedCount = 0;
    std::uint32_t vertexCount = 0;
    std::array<Wanted, MaxInputs> wanted{};
    std::size_t writeCount = 0;
    std::size_t writtenCount = 0;
    std::array<Span, MaxWrites> wantedWrites{};
    std::vector<LargeRead> largeReads;
    std::vector<DrawChain::Served> placedSpans;
    std::vector<std::uint64_t> placedConstants;
    std::array<PageEntry, PageSlots> pageEntries{};
    std::array<SpanEntry, SpanSlots> spanEntries{};
    std::array<ConstantEntry, ConstantSlots> constantEntries{};
};

[[nodiscard]] Reference Add(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters);
bool NoteCall(const Reference& reference, const std::shared_ptr<const Resolve::ResolvedDraw>& draw, const Pm4::DrawParameters& parameters);
[[nodiscard]] bool TakesDispatch(const Resolve::ResolvedDraw& dispatch);
[[nodiscard]] Reference AddDispatch(const Resolve::ResolvedDraw& dispatch);
bool AnswerMemory(const Reference& reference);
[[nodiscard]] bool AnswersBlocks();
void Close();
void CollectTouches(const Reference& reference, Resolve::ResolvedDraw& draw);

[[nodiscard]] std::string WriterLine();

enum class BlockStop : std::uint8_t { Input, Aliased, Changed, Feedback, Ghosts, Records, Uploads, Stores, Unmapped, Place, Count };
[[nodiscard]] std::string_view BlockStopName(BlockStop stop);
[[nodiscard]] bool ChecksBlocks();

struct Counts {
    std::uint64_t packed = 0;
    std::uint64_t checks = 0;
    std::uint64_t split = 0;
    std::uint64_t alone = 0;
    std::uint64_t older = 0;
    std::uint64_t renewed = 0;
    std::uint64_t changed = 0;
    std::uint64_t remapped = 0;
    std::uint64_t keptMapped = 0;
    std::uint64_t unusable = 0;
    std::uint64_t left = 0;
    std::uint64_t placed = 0;
    std::uint64_t repeated = 0;
    std::uint64_t compared = 0;
    std::uint64_t differed = 0;
    std::uint64_t blocks = 0;
    std::uint64_t blockDraws = 0;
    std::uint64_t whole = 0;
    std::uint64_t wholeRanges = 0;
    std::uint64_t taken = 0;
    std::uint64_t answered = 0;
    std::uint64_t openRuns = 0;
    std::uint64_t unanswered = 0;
    std::uint64_t answersOutdated = 0;
    std::uint64_t answeredConstants = 0;
    std::array<std::uint64_t, static_cast<std::size_t>(BlockStop::Count)> stops{};
    std::array<std::uint64_t, static_cast<std::size_t>(DrawChain::Miss::Count)> misses{};
};

[[nodiscard]] std::string Line(const Counts& now, const Counts& before);

}

#endif
