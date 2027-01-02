#include "prx/libSceAgcDriver/Unified/include/DrawPacks.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Pipeline.hpp"
#include "prx/libSceAgcDriver/Graphics/include/VertexInput.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawInputs.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/KnownReads.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libkernel/include/Api.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <numeric>
#include <shared_mutex>
#include <thread>
#include <tuple>
#include <utility>

namespace AgcDriver::Unified::DrawPacks {

static_assert(PushBytes == Graphics::PipelinePushConstantBytes);

namespace {

constexpr std::size_t WordBytes = sizeof(std::uint32_t);
constexpr std::uint32_t WordsAlignment = 16;
constexpr std::uint64_t LineBytes = 64;
constexpr std::uint64_t InputLimitBytes = std::uint64_t{1} << 31u;
constexpr std::uint64_t TouchedDataBytes = 1024;
constexpr std::uint64_t TouchedConstantBytes = 128;
constexpr std::uint64_t DispatchArgumentBytes = 3 * WordBytes;

constexpr std::uint64_t alignUp(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

bool placesWords(Bindings::Source source) {
    return source != Bindings::Source::PageTable && source != Bindings::Source::Fault && source != Bindings::Source::TableMap;
}

bool readsPageTable(const Resolve::ResolvedDraw& draw) {
    return std::ranges::any_of(draw.layout.bindings, [](const auto& binding) { return binding.source == Bindings::Source::PageTable; });
}

std::uint64_t keyOf(const Layout& layout) {
    auto key = (std::uint64_t{layout.pushBytes} << 32u) | layout.wordBytes;
    const auto mix = [&key](std::uint64_t low, std::uint64_t high) { key = (std::rotl(key, 23) ^ (low | (high << 32u))) * 0x9e3779b97f4a7c15ull; };
    for (std::uint32_t index = 0; index < layout.blockCount; ++index) mix(layout.blocks[index].at, (std::uint64_t{layout.blocks[index].set} << 8u) | layout.blocks[index].slot);
    for (const auto& stage : layout.stages) {
        mix(stage.slots, stage.slotBytes);
        mix(stage.known[0], stage.known[1]);
    }
    return key;
}

bool prefersOwned(const ShaderRecompiler::RecompileResult& result) {
    return std::ranges::any_of(result.bindings, [](const auto& binding) { return binding.role == ShaderRecompiler::DescriptorRole::BdaPagetable; });
}

struct Tally {
    std::atomic<std::uint64_t> packs{0};
    std::atomic<std::uint64_t> draws{0};
    std::atomic<std::uint64_t> spans{0};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<std::uint64_t> pages{0};
    std::atomic<std::uint64_t> copies{0};
    std::atomic<std::uint64_t> copiedBytes{0};
    std::atomic<std::uint64_t> large{0};
    std::atomic<std::uint64_t> unplain{0};
    std::atomic<std::uint64_t> full{0};
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Refusal::Count)> refusals{};
    std::atomic<std::uint64_t> answered{0};
    std::atomic<std::uint64_t> openRuns{0};
    std::atomic<std::uint64_t> leavesInputs{0};
    std::atomic<std::uint64_t> leavesConstants{0};
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Unanswered::Count)> unanswered{};
};

Tally& tally() {
    static auto& shared = *new Tally();
    return shared;
}

class PackPool {
public:
    std::shared_ptr<Pack> Take() {
        std::unique_ptr<Pack> pack;
        {
            std::lock_guard lock(mutex);
            if (!spare.empty()) {
                pack = std::move(spare.back());
                spare.pop_back();
            }
            fewest = std::min(fewest, spare.size());
        }
        if (pack == nullptr) pack = std::make_unique_for_overwrite<Pack>();
        pack->ready.store(0u, std::memory_order_relaxed);
        pack->answered.store(0u, std::memory_order_relaxed);
        pack->id = next.fetch_add(1u, std::memory_order_relaxed) + 1u;
        return {pack.release(), [this](Pack* done) { give(std::unique_ptr<Pack>(done)); }};
    }

private:
    static constexpr std::size_t SpareLimit = 1024;
    static constexpr std::size_t LeastKept = 64;
    static constexpr std::size_t GivenPerLook = 4096;

    void give(std::unique_ptr<Pack> pack) {
        for (auto& chunk : pack->chunks) chunk.reset();
        const std::size_t limit = CpuCacheProfile::Current().nonTemporalStaging ? LeastKept : SpareLimit;
        std::vector<std::unique_ptr<Pack>> unused;
        std::lock_guard lock(mutex);
        if (spare.size() < limit) spare.push_back(std::move(pack));
        if (++given < GivenPerLook) return;
        given = 0;
        if (const auto idle = std::min(std::exchange(fewest, spare.size()), spare.size()); idle > LeastKept) {
            const auto end = spare.begin() + static_cast<std::ptrdiff_t>(idle / 2u);
            unused.assign(std::make_move_iterator(spare.begin()), std::make_move_iterator(end));
            spare.erase(spare.begin(), end);
        }
    }

    SrwMutex mutex;
    std::vector<std::unique_ptr<Pack>> spare;
    std::size_t fewest = 0;
    std::size_t given = 0;
    std::atomic<std::uint64_t> next{0};
};

PackPool& packs() {
    static auto& pool = *new PackPool();
    return pool;
}

struct ReadableEntry {
    std::uint64_t address = 0;
    std::uint64_t allocations = 0;
    std::uint64_t forgets = 0;
};

struct ReadableEpochCache {
    std::uint64_t allocations = 0;
    std::uint64_t forgets = 0;
    bool active = false;
};

ReadableEpochCache& readableEpochCache() {
    static FastTls<ReadableEpochCache> cache;
    return cache.Get();
}

struct ReadableEpochScope {
    ReadableEpochCache& cache;
    bool previous;
    ReadableEpochScope(std::uint64_t allocations, std::uint64_t forgets) : cache(readableEpochCache()), previous(cache.active) {
        if (!previous) {
            cache.allocations = allocations;
            cache.forgets = forgets;
            cache.active = true;
        }
    }
    ~ReadableEpochScope() { cache.active = previous; }
    ReadableEpochScope(const ReadableEpochScope&) = delete;
    ReadableEpochScope& operator=(const ReadableEpochScope&) = delete;
};

bool readablePage(std::uint64_t address, std::uint64_t bytes) {
    static FastTls<std::array<ReadableEntry, 1024>> entries;
    auto& entry = entries.Get()[static_cast<std::size_t>((address * 0x9e3779b97f4a7c15ull) >> 54u)];
    const auto& cached = readableEpochCache();
    const auto allocations = cached.active ? cached.allocations : GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto forgets = cached.active ? cached.forgets : GuestMemory::ForgetSerial();
    if (entry.address == address && entry.allocations == allocations && entry.forgets == forgets) return true;
    const auto* const pointer = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address));
    if (!GuestArena::GuestArenaContains_nid_postfix(pointer, static_cast<std::size_t>(bytes)) || !GuestMemory::Accessible(pointer, static_cast<std::size_t>(bytes), false)) return false;
    entry = {address, allocations, forgets};
    return true;
}

bool plainMemory(std::uint64_t address, std::uint64_t bytes) {
    auto& core = MemoryCore::Get();
    const auto& pages = core.Pages();
    return pages.NoGpuOwnedIn(address, bytes) && !pages.GpuWrittenIn(address, bytes) && !core.Written().Any(address, bytes) && readablePage(address, bytes);
}

std::uint64_t settledMemory(std::uint64_t address, std::uint64_t bytes, bool reads) {
    constexpr std::uint64_t PageLimit = 262144u;
    auto& core = MemoryCore::Get();
    const auto& pages = core.Pages();
    const auto now = core.BusyCheckEpoch();
    if (pages.QuietIn(address, bytes)) return now;
    const auto floor = core.BusyCheckFloor();
    const std::array<GuestRange, 1> span{{{address, bytes}}};
    return floor != 0u && pages.RegisteredIn(address, bytes) && pages.AlreadyCheckedIn(span, floor, PageLimit, true, reads) && core.BusyCheckFloor() == floor ? floor : 0u;
}

bool mappedMemory(std::uint64_t address, std::uint64_t bytes) {
    struct MappedEntry {
        std::uint64_t first = 0;
        std::uint64_t bytes = 0;
        std::uint64_t removals = 0;
        bool valid = false;
    };
    static FastTls<std::array<MappedEntry, 512>> cacheTls;
    const auto first = address & ~(Page - 1u);
    const auto spanBytes = alignUp(address + bytes, Page) - first;
    auto& service = ResidencyService::Get();
    const auto removals = service.Removals();
    auto& entry = cacheTls.Get()[static_cast<std::size_t>(((first * 0x9e3779b97f4a7c15ull) ^ (spanBytes * 0xbf58476d1ce4e5b9ull)) >> 55u)];
    if (entry.valid && entry.first == first && entry.bytes == spanBytes && entry.removals == removals) return true;
    const std::array<GuestRange, 1> span{{{address, bytes}}};
    if (!service.UnmappedPagesIn(span).empty()) return false;
    if (service.Removals() == removals) entry = {first, spanBytes, removals, true};
    return true;
}

bool placeInMirror(std::uint64_t address, std::uint64_t bytes, DrawChain::Served& out) {
    struct MirrorCacheEntry {
        std::uint64_t first = 0;
        std::uint64_t bytes = 0;
        std::uint64_t removals = 0;
        std::uint64_t device = 0;
        std::uint64_t handle = 0;
        std::uint64_t offset = 0;
    };
    static FastTls<std::array<MirrorCacheEntry, 512>> cacheTls;
    const auto first = address & ~(Page - 1u);
    const auto spanBytes = alignUp(address + bytes, Page) - first;
    auto& service = ResidencyService::Get();
    const auto removals = service.Removals();
    auto& entry = cacheTls.Get()[static_cast<std::size_t>(((first * 0x9e3779b97f4a7c15ull) ^ (spanBytes * 0xbf58476d1ce4e5b9ull)) >> 55u)];
    if (entry.handle != 0u && entry.first == first && entry.bytes == spanBytes && entry.removals == removals) {
        out = {entry.device + (address - first), entry.handle, entry.offset + (address - first)};
        return true;
    }
    const auto place = service.Translate(first, spanBytes);
    if (place && place->address != 0u && place->handle != 0u) {
        if (service.Removals() == removals) entry = {first, spanBytes, removals, place->address, place->handle, place->offset};
        out = {place->address + (address - first), place->handle, place->offset + (address - first)};
        return true;
    }
    RouteMemory::OwnedSpan owned{};
    if (!RouteMemory::FindServed(first, spanBytes, &owned) || owned.address == 0u || owned.handle == 0u) return false;
    const auto baseOffset = first - owned.origin;
    if (service.Removals() == removals) entry = {first, spanBytes, removals, owned.address, owned.handle, baseOffset};
    out = {owned.address + (address - first), owned.handle, baseOffset + (address - first)};
    return true;
}

Writer& threadWriter() {
    static FastTls<Writer> writers;
    return writers.Get();
}

}

DrawChain::Mode Chosen() {
    static const auto mode = DrawChain::Chosen() == DrawChain::Mode::Off ? DrawChain::Mode::Off : DrawChain::ModeOf(std::getenv("APS5_RECODE_DRAW_PACK"));
    return mode;
}

std::uint32_t CompareEvery() {
    static const auto every = DrawChain::CompareEveryOf(std::getenv("APS5_RECODE_DRAW_PACK"));
    return every;
}

const Memory& GuestMemoryView() {
    static constexpr Memory view{&plainMemory, [] { return Events::Shared().SettledSerial(); }, [](std::uint64_t address, std::uint64_t bytes) { return DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(address), static_cast<std::size_t>(bytes)); }, [] { return MemoryCore::Get().BusyCheckEpoch(); }, &settledMemory, &mappedMemory, &placeInMirror, [] { return ResidencyService::Get().Removals(); }, [](std::uint64_t address, std::uint64_t bytes) { return MemoryCore::Get().Pages().QuietIn(address, bytes); }, [] { return MemoryCore::Get().WriteFaultEpoch(); }};
    return view;
}

bool LayOut(const Resolve::ResolvedDraw& draw, std::uint64_t alignment, Layout& out) {
    out = {};
    const auto refuse = [&out](Unfit why) {
        out.unfit = why;
        return false;
    };
    if (draw.stages.empty() || draw.stages.size() > MaxStages || alignment == 0u) return refuse(Unfit::Program);
    const auto placeKnown = [&](std::size_t stage, std::size_t begin, std::size_t end) {
        const auto& bindings = draw.stages[stage].program.variant->info.bindings;
        const std::size_t count = bindings.knownBufferCount;
        if (count == 0u) return begin;
        const auto first = begin + std::size_t{bindings.KnownBufferDword()} * WordBytes;
        const auto last = first + ((count - 1u) * ShaderRecompiler::KnownBufferDwords + KnownWords) * WordBytes;
        const auto place = std::ranges::find(out.stages[stage].known, NoPlace);
        if (last > end || place == out.stages[stage].known.end()) return end + 1u;
        *place = static_cast<std::uint32_t>(first);
        return last;
    };
    std::size_t pushEnd = 0;
    for (std::size_t stage = 0; stage < draw.stages.size(); ++stage) {
        const auto& program = draw.stages[stage].program;
        if (program.result == nullptr) return refuse(Unfit::Program);
        const auto size = program.words.pushConstants.size();
        if (size == 0u) continue;
        const std::size_t begin = program.pushOffset;
        if (begin + size > PushBytes) return refuse(Unfit::Push);
        pushEnd = std::max(pushEnd, begin + size);
        const auto slots = std::size_t{program.result->directSlotDword} * WordBytes;
        if (!DrawInputs::HasShaderData(*program.result) && slots < size) {
            out.stages[stage].slots = static_cast<std::uint32_t>(begin + slots);
            out.stages[stage].slotBytes = static_cast<std::uint32_t>(size - slots);
        }
        if (program.variant != nullptr && program.variant->info.bindings.UsesPushData()) {
            const auto end = placeKnown(stage, begin, PushBytes);
            if (end > PushBytes) return refuse(Unfit::Push);
            pushEnd = std::max(pushEnd, end);
        }
    }
    out.pushBytes = static_cast<std::uint32_t>(pushEnd);
    out.wordsBegin = static_cast<std::uint32_t>(alignUp(pushEnd, WordsAlignment));
    std::array<std::uint8_t, 2> counts{};
    std::size_t used = 0;
    for (const auto& binding : draw.layout.bindings) {
        if (binding.count != 1u || binding.set > 1u || binding.stage >= draw.stages.size()) return refuse(Unfit::Bindings);
        if (!placesWords(binding.source)) continue;
        if (binding.source != Bindings::Source::Words || counts[binding.set] == SetBlocks) return refuse(Unfit::Bindings);
        const auto& stage = draw.stages[binding.stage];
        const auto& program = stage.program;
        const bool data = DrawInputs::ShaderDataBinding(stage, binding.index);
        const auto slots = std::size_t{program.result->directSlotDword} * WordBytes;
        const auto slotEnd = data && !stage.deferredImages.empty() ? slots + stage.slots.size() * WordBytes : 0u;
        const auto dataBytes = data && program.variant != nullptr ? std::size_t{program.variant->info.bindings.ShaderDataDwords()} * WordBytes : 0u;
        const auto bytes = std::max<std::size_t>({DrawInputs::WordsOf(program.words, program, binding.index).size_bytes(), slotEnd, dataBytes, 16u});
        used = static_cast<std::size_t>(alignUp(used, alignment));
        const auto at = out.wordsBegin + used;
        if (at + bytes > DrawDataBytes) return refuse(Unfit::Words);
        out.blocks[out.blockCount++] = {static_cast<std::uint32_t>(at), static_cast<std::uint8_t>(binding.set), counts[binding.set]++};
        if (data) {
            if (slots < bytes) {
                out.stages[binding.stage].slots = static_cast<std::uint32_t>(at + slots);
                out.stages[binding.stage].slotBytes = static_cast<std::uint32_t>(bytes - slots);
            }
            if (program.variant != nullptr && placeKnown(binding.stage, at, at + bytes) > at + bytes) return refuse(Unfit::Words);
        }
        used += bytes;
    }
    out.wordBytes = static_cast<std::uint32_t>(used);
    out.key = keyOf(out);
    return true;
}

void FillWords(const Resolve::ResolvedDraw& draw, const Layout& layout, std::span<std::byte> out) {
    std::memset(out.data(), 0, layout.Bytes());
    for (const auto& stage : draw.stages) {
        const auto& push = stage.program.words.pushConstants;
        if (!push.empty()) std::memcpy(out.data() + stage.program.pushOffset, push.data(), push.size());
    }
    const auto* block = layout.blocks.data();
    for (const auto& binding : draw.layout.bindings) {
        if (!placesWords(binding.source)) continue;
        const auto& program = draw.stages[binding.stage].program;
        const auto words = DrawInputs::WordsOf(program.words, program, binding.index);
        if (!words.empty()) std::memcpy(out.data() + block->at, words.data(), words.size_bytes());
        ++block;
    }
}

Arena& Arena::Get() {
    static auto& shared = *new Arena();
    return shared;
}

void Arena::Attach(std::shared_ptr<void> owner, std::span<std::byte> bytes, std::uint64_t device, std::uint64_t alignment, std::uint64_t zero) {
    const auto count = std::min(bytes.size() / ChunkBytes, MaxChunks);
    std::lock_guard lock(mutex);
    held = std::move(owner);
    room = bytes;
    base = device;
    facts = {++generations, alignment, zero};
    factsAlignment.store(alignment, std::memory_order_relaxed);
    factsZero.store(zero, std::memory_order_relaxed);
    generation.store(facts.generation, std::memory_order_seq_cst);
    spare.resize(count);
    for (std::size_t index = 0; index < count; ++index) spare[index] = static_cast<std::uint32_t>(count - 1u - index);
    lowest = count;
}

void Arena::Detach() {
    std::shared_ptr<void> dropped;
    std::vector<std::shared_ptr<Seat>> writers;
    {
        std::lock_guard lock(mutex);
        generation.store(0u, std::memory_order_seq_cst);
        factsAlignment.store(0u, std::memory_order_relaxed);
        factsZero.store(0u, std::memory_order_relaxed);
        dropped = std::move(held);
        writers = seats;
        facts = {};
        room = {};
        base = 0;
        spare.clear();
        lowest = 0;
    }
    for (const auto& writer : writers) {
        while (writer->busy.load(std::memory_order_seq_cst)) std::this_thread::yield();
    }
}

std::shared_ptr<Arena::Seat> Arena::Join() {
    auto seat = std::make_shared<Seat>();
    std::lock_guard lock(mutex);
    seats.push_back(seat);
    return seat;
}

void Arena::Leave(const std::shared_ptr<Seat>& seat) {
    std::lock_guard lock(mutex);
    std::erase(seats, seat);
}

Arena::Facts Arena::Current() const {
    for (;;) {
        const auto gen = generation.load(std::memory_order_acquire);
        if (gen == 0u) return {};
        const auto alignment = factsAlignment.load(std::memory_order_relaxed);
        const auto zero = factsZero.load(std::memory_order_relaxed);
        if (generation.load(std::memory_order_acquire) == gen) return {gen, alignment, zero};
    }
}

std::shared_ptr<const Chunk> Arena::Take() {
    std::unique_ptr<Chunk> chunk;
    {
        std::lock_guard lock(mutex);
        if (spare.empty()) return nullptr;
        const auto index = spare.back();
        spare.pop_back();
        lowest = std::min(lowest, spare.size());
        chunk = std::make_unique<Chunk>(Chunk{room.subspan(index * ChunkBytes, ChunkBytes), base + index * ChunkBytes, facts.generation, index});
    }
    return {chunk.release(), [this](const Chunk* done) {
        release(*done);
        delete done;
    }};
}

void Arena::release(const Chunk& chunk) {
    std::lock_guard lock(mutex);
    if (chunk.generation == facts.generation) spare.push_back(chunk.index);
}

std::size_t Arena::Free() const {
    std::shared_lock lock(mutex);
    return spare.size();
}

std::size_t Arena::Lowest() const {
    std::shared_lock lock(mutex);
    return lowest;
}

namespace {

bool packsArguments(const Pm4::DrawParameters& parameters) {
    if (!parameters.indirect.has_value()) return true;
    const auto& args = *parameters.indirect;
    return !args.drawIndexEnabled && args.drawIndexSgpr < 0 && !args.countIndirect && args.arguments != 0u && args.RangeBytes() != 0u;
}

}

std::string_view RefusalName(Refusal refusal) {
    switch (refusal) {
        case Refusal::None: return "none";
        case Refusal::Off: return "no arena";
        case Refusal::Incomplete: return "incomplete";
        case Refusal::Indirect: return "indirect";
        case Refusal::Writes: return "many writes";
        case Refusal::EmptyWrites: return "writes to nowhere known";
        case Refusal::UnnotedWrites: return "writes outside the notes";
        case Refusal::Inputs: return "vertex or index input";
        case Refusal::Known: return "known buffer";
        case Refusal::Words: return "words";
        case Refusal::PushWords: return "push words";
        case Refusal::ManyWords: return "many words";
        case Refusal::OtherBindings: return "other bindings";
        case Refusal::Size: return "size";
        case Refusal::Count: break;
    }
    return "?";
}

Writer::Writer(Arena& arena, const Memory& memory) : arena(arena), memory(memory), seat(arena.Join()) {}

Writer::~Writer() {
    Close();
    arena.Leave(seat);
}

Writer::PageEntry& Writer::pageEntry(std::uint64_t page) {
    auto& entry = pageEntries[static_cast<std::size_t>((page * 0x9e3779b97f4a7c15ull) >> 55u)];
    if (entry.stamp != stamp || entry.page != page) entry = {page, stamp};
    return entry;
}

Refusal Writer::writesOf(const Resolve::ResolvedDraw& draw) {
    writeCount = 0;
    if (!draw.readPages.writes) return Refusal::None;
    for (std::size_t index = 0; index < std::min(draw.imageBegin, draw.uses.size()); ++index) {
        const auto& use = draw.uses[index];
        if (!use.write || use.size == 0u || (index >= draw.targetBegin && index < draw.targetEnd)) continue;
        if (writeCount == MaxWrites) return Refusal::Writes;
        wantedWrites[writeCount++] = {use.address, use.size};
    }
    return Refusal::None;
}

Refusal Writer::knownOf(const Resolve::ResolvedDraw& draw, std::size_t& count) {
    count = 0;
    writtenCount = 0;
    const auto notes = [&](const auto& span) {
        return std::any_of(wantedWrites.begin(), wantedWrites.begin() + static_cast<std::ptrdiff_t>(writeCount), [&](const Span& write) { return write.address >= span.address && write.address + write.bytes <= span.address + span.bytes; });
    };
    for (const auto& stage : draw.stages) {
        if (stage.program.result == nullptr) return Refusal::Incomplete;
        if (stage.program.variant == nullptr) continue;
        const auto& info = stage.program.variant->info;
        const std::size_t many = info.bindings.knownBufferCount;
        if (many == 0u) continue;
        if (stage.knownBuffers.size() != many) return Refusal::Known;
        for (std::size_t index = 0; index < many; ++index) {
            const auto& span = stage.knownBuffers[index];
            if (span.written) {
                if (span.address == 0u || span.bytes == 0u) {
                    if (!span.empty) return Refusal::EmptyWrites;
                    continue;
                }
                if (!notes(span)) return Refusal::UnnotedWrites;
                if (++writtenCount > MaxWrites) return Refusal::Writes;
            } else if (span.address == 0u || span.bytes == 0u) {
                if (!span.empty) return Refusal::Known;
            } else if (span.bytes > DrawInputs::KnownBufferLimitBytes || KnownReads::EndsInsideFixedReads(span.bytes, KnownReads::FixedBytes(info.info.knownBuffers, index))) {
                return Refusal::Known;
            }
        }
        count += many;
    }
    return count > MaxKnown ? Refusal::Known : Refusal::None;
}

Refusal Writer::inputsOf(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    const auto& attributes = draw.stages.front().program.vertexAttributes;
    if (attributes.size() > MaxVertexBuffers) return Refusal::Inputs;
    wantedCount = 0;
    const auto add = [&](std::uint64_t first, std::uint64_t last) {
        if (first == 0u || last <= first || last - first > InputLimitBytes) return false;
        wanted[wantedCount++] = {first, last, 0u};
        return true;
    };
    try {
        for (const auto& attribute : attributes) {
            if (Graphics::NullVertexDescriptor(attribute) || Graphics::VertexFetchOutOfRange(attribute) || Graphics::VertexFetchUsesZeroBuffer(attribute) || attribute.fetchIndex > 1u) return Refusal::Inputs;
            const auto address = DrawInputs::VertexAddress(attribute);
            const auto end = address + Graphics::VertexBufferExtent(attribute);
            const auto extended = DrawInputs::UnclampedEnd(attribute, address, end);
            if (!add(address, extended)) return Refusal::Inputs;
        }
    } catch (const std::exception&) {
        return Refusal::Inputs;
    }
    vertexCount = wantedCount;
    if (!parameters.indexed) return Refusal::None;
    if (parameters.indexSize != 2u && parameters.indexSize != 4u) return Refusal::Inputs;
    if (draw.state->stages.mesh.has_value()) return parameters.indexAddress != 0u && parameters.indexCount != 0u ? Refusal::None : Refusal::Inputs;
    return add(parameters.indexAddress, parameters.indexAddress + std::uint64_t{parameters.indexCount} * parameters.indexSize) ? Refusal::None : Refusal::Inputs;
}

bool Writer::fits(const Resolve::ResolvedDraw& draw, std::size_t many) const {
    return draws < Pack::Draws && spans + wantedCount <= Pack::Spans && reads + draw.readPages.others.size() + draw.readPages.decode.size() + 2u * many + 2u + writeCount <= Pack::Reads &&
        writes + writeCount <= Pack::Writes && written + writtenCount <= Pack::Writes &&
        runs + wantedCount + draw.readPages.others.size() + draw.readPages.decode.size() + 3u * many + 2u + writeCount <= Pack::Runs && pages + 2u * many <= Pack::Pages && constants + many <= Pack::Constants && inputs + wantedCount <= Pack::Inputs && known + 2u * many <= Pack::Known && data + layout.Bytes() <= Pack::DataBytes;
}

void Writer::begin(const Resolve::ResolvedDraw& draw, std::uint64_t allocations) {
    Close();
    facts = arena.Current();
    pack = packs().Take();
    pack->arena = facts.generation;
    pack->allocations = allocations;
    pack->epoch = memory.epoch != nullptr ? memory.epoch() : 0u;
    pack->stamp = memory.changes();
    for (auto& word : pack->copiedUnquiet) word.store(0u, std::memory_order_relaxed);
    for (auto& word : pack->unquietConstants) word.store(0u, std::memory_order_relaxed);
    state = draw.state;
    submission = draw.operation.submission;
    queue = draw.operation.queue;
    if (++stamp == 0u) {
        pageEntries.fill({});
        spanEntries.fill({});
        constantEntries.fill({});
        stamp = 1u;
    }
    draws = spans = reads = pages = pagesFrom = constantPages = constants = runs = readRuns = openRuns = chunks = inputs = known = writes = written = data = 0u;
    full = false;
    largeReads.clear();
}

void Writer::Close() {
    if (pack == nullptr) return;
    auto& shared = tally();
    const auto add = [](std::atomic<std::uint64_t>& total, std::uint64_t count) {
        if (count != 0u) total.fetch_add(count, std::memory_order_relaxed);
    };
    if (draws != 0u) add(shared.packs, 1u);
    add(shared.draws, draws);
    add(shared.spans, spans);
    add(shared.reads, reads);
    add(shared.pages, pages);
    add(shared.copies, std::exchange(copies, 0u));
    add(shared.copiedBytes, std::exchange(copiedBytes, 0u));
    add(shared.large, std::exchange(large, 0u));
    add(shared.unplain, std::exchange(unplain, 0u));
    add(shared.full, std::exchange(refusedCopies, 0u));
    add(shared.answered, std::exchange(answeredCount, 0u));
    add(shared.openRuns, std::exchange(openRunsCount, 0u));
    add(shared.leavesInputs, std::exchange(leavesInputsCount, 0u));
    add(shared.leavesConstants, std::exchange(leavesConstantsCount, 0u));
    pack.reset();
    state.reset();
    called.reset();
}

std::uint32_t Writer::spanFor(std::uint64_t first, std::uint64_t last, bool vertex) {
    const auto bytes = last - first;
    auto& entry = spanEntries[static_cast<std::size_t>(((first ^ (bytes << 32u) ^ (vertex ? 0x517cc1b727220a95ull : 0ull)) * 0x9e3779b97f4a7c15ull) >> 55u)];
    if (entry.stamp == stamp && entry.address == first && entry.bytes == bytes && entry.vertex == vertex) return entry.index;
    for (auto index = spans; index-- > 0u;) {
        const auto& held = pack->spans[index];
        if (held.vertex == vertex && held.address <= first && last <= held.address + held.bytes) {
            entry = {first, bytes, stamp, index, vertex};
            return index;
        }
    }
    const auto page = first & ~(Page - 1u);
    pack->spans[spans] = {first, bytes, vertex, memory.aliased != nullptr && memory.aliased(page, alignUp(last, Page) - page)};
    pack->served[spans] = {};
    entry = {first, bytes, stamp, spans, vertex};
    return spans++;
}

void Writer::addInputs(Draw& entry) {
    constexpr auto limit = DrawInputs::InputCopyLimitBytes;
    const auto wide = [&](const Wanted& input) { return input.end - input.begin > limit; };
    std::array<std::uint8_t, MaxInputs> order;
    std::iota(order.begin(), order.begin() + wantedCount, std::uint8_t{0});
    std::sort(order.begin(), order.begin() + wantedCount, [&](std::uint8_t left, std::uint8_t right) {
        const auto& a = wanted[left];
        const auto& b = wanted[right];
        return std::tuple{left < vertexCount, wide(a), a.begin} < std::tuple{right < vertexCount, wide(b), b.begin};
    });
    for (std::uint32_t at = 0; at < wantedCount;) {
        const bool large = wide(wanted[order[at]]);
        const bool vertex = order[at] < vertexCount;
        const auto first = wanted[order[at]].begin;
        auto last = wanted[order[at]].end;
        auto next = at + 1u;
        for (; next < wantedCount; ++next) {
            const auto& other = wanted[order[next]];
            const auto joined = std::max(last, other.end);
            if ((order[next] < vertexCount) != vertex || wide(other) != large || other.begin >= last || (!large && joined - first > limit)) break;
            last = joined;
        }
        const auto span = spanFor(first, last, vertex);
        for (; at < next; ++at) wanted[order[at]].span = span;
    }
    for (std::uint32_t index = 0; index < wantedCount; ++index) {
        const auto& input = wanted[index];
        pack->inputs[inputs + index] = {input.span, static_cast<std::uint32_t>(input.begin - pack->spans[input.span].address)};
    }
    entry.inputsBegin = inputs;
    entry.vertexCount = static_cast<std::uint8_t>(vertexCount);
    entry.indexed = wantedCount != vertexCount;
    inputs += wantedCount;
}

void Writer::markRead(std::uint16_t read) {
    if (read != NoRead) pack->readBits[draws][read / 64u] |= std::uint64_t{1} << (read % 64u);
}

std::uint16_t Writer::addRead(std::uint64_t address, std::uint64_t bytes, DrawChain::Level level, bool decode) {
    const auto first = address & ~(Page - 1u);
    const auto last = alignUp(address + bytes, Page);
    const auto added = static_cast<std::uint16_t>(reads);
    if (last - first <= DrawChain::CheckedRanges::SmallPages * Page) {
        const auto code = static_cast<std::uint8_t>(static_cast<std::uint8_t>(level) + 1u);
        const auto pageCount = static_cast<std::size_t>((last - first) / Page);
        std::array<std::uint16_t, DrawChain::CheckedRanges::SmallPages> covering;
        bool held = true;
        for (std::size_t index = 0; index < pageCount; ++index) {
            const auto& entry = pageEntry(first + index * Page);
            held = held && entry.level >= code;
            covering[index] = entry.read;
        }
        if (held) {
            for (std::size_t index = 0; index < pageCount; ++index) markRead(covering[index]);
            return covering[0];
        }
        for (std::size_t index = 0; index < pageCount; ++index) {
            auto& entry = pageEntry(first + index * Page);
            if (entry.level >= code) continue;
            entry.level = code;
            entry.read = added;
        }
    } else {
        const auto covering = std::ranges::find_if(largeReads, [&](const auto& held) { return held.level >= level && held.span.address <= first && last <= held.span.address + held.span.bytes; });
        if (covering != largeReads.end()) {
            markRead(covering->read);
            return covering->read;
        }
        largeReads.push_back({{first, last - first}, added, level});
    }
    pack->reads[reads++] = {address, bytes, level, decode};
    markRead(added);
    return added;
}

bool Writer::copyable(std::uint64_t address, std::uint64_t bytes, std::uint16_t& read, std::uint16_t& refsBegin, std::uint8_t& refsCount) {
    static_assert(Pack::Pages <= 256u);
    const auto first = address & ~(Page - 1u);
    const auto last = alignUp(address + bytes, Page);
    const auto pageCount = static_cast<std::uint32_t>((last - first) / Page);
    if (pages + pageCount > Pack::Pages || constantPages + pageCount > Pack::ConstantPages || reads >= Pack::Reads) return false;
    for (auto page = first; page < last; page += Page) {
        auto& entry = pageEntry(page);
        if (entry.copies == 0u) entry.copies = memory.plain(page, Page) ? 1u : 2u;
        if (entry.copies != 1u) return false;
    }
    read = addRead(first, last - first, DrawChain::Level::Ordered, false);
    refsBegin = static_cast<std::uint16_t>(constantPages);
    refsCount = 0u;
    for (auto page = first; page < last; page += Page) {
        auto& entry = pageEntry(page);
        if (!std::exchange(entry.listed, true)) {
            if (pages != pagesFrom && pack->pages[pages - 1u].address + pack->pages[pages - 1u].bytes == page) pack->pages[pages - 1u].bytes += Page;
            else pack->pages[pages++] = {page, Page};
            entry.place = static_cast<std::uint8_t>(pages - 1u);
        }
        if (refsCount == 0u || pack->constantPages[refsBegin + refsCount - 1u] != entry.place) {
            pack->constantPages[constantPages++] = entry.place;
            ++refsCount;
        }
    }
    return true;
}

std::uint64_t Writer::copy(std::uint64_t address, std::uint64_t bytes) {
    const auto size = static_cast<std::size_t>(alignUp(bytes, facts.alignment));
    if (!full && (chunk == nullptr || chunk->generation != facts.generation || chunkUsed + size > chunk->bytes.size())) {
        chunk = arena.Take();
        chunkUsed = 0;
        full = chunk == nullptr || chunk->generation != facts.generation;
    }
    if (!full && (chunks == 0u || pack->chunks[chunks - 1u] != chunk)) {
        full = chunks == Pack::Chunks;
        if (!full) pack->chunks[chunks++] = chunk;
    }
    if (full) {
        ++refusedCopies;
        return 0u;
    }
    CpuCacheProfile::CopyStaging(chunk->bytes.data() + chunkUsed, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), static_cast<std::size_t>(bytes));
    const auto device = chunk->device + chunkUsed;
    chunkUsed += size;
    copied = true;
    ++copies;
    copiedBytes += bytes;
    return device;
}

std::uint32_t Writer::constantFor(std::uint64_t address, std::uint32_t bytes, bool owned) {
    auto& entry = constantEntries[static_cast<std::size_t>(((address ^ (std::uint64_t{bytes} << 40u)) * 0x9e3779b97f4a7c15ull) >> 54u)];
    if (entry.stamp == stamp && entry.address == address && entry.bytes == bytes && entry.owned == owned) {
        if (entry.read != NoRead) {
            const auto first = address & ~(Page - 1u);
            const auto last = alignUp(address + bytes, Page);
            if (last - first <= Page) markRead(entry.read);
            else static_cast<void>(addRead(first, last - first, DrawChain::Level::Ordered, false));
        }
        return entry.index;
    }
    std::uint64_t device = 0;
    std::uint16_t refsBegin = 0;
    std::uint8_t refsCount = 0;
    entry = {address, bytes, stamp, constants, NoRead, owned};
    const bool skipQuiet = bytes > DirectCopyLimitBytes && bytes <= CopyLimitBytes && owned && memory.quiet != nullptr && memory.quiet(address, bytes);
    if (bytes > CopyLimitBytes) ++large;
    else if (skipQuiet) {
        // Clean owned medium constants can be placed directly in the mirror during AnswerMemory.
    } else if (!copyable(address, bytes, entry.read, refsBegin, refsCount)) ++unplain;
    else {
        const std::uint64_t faultBefore = memory.faultEpoch != nullptr ? memory.faultEpoch() : 0u;
        const bool wasQuiet = memory.quiet != nullptr && memory.quiet(address, bytes);
        device = copy(address, bytes);
        if (device != 0u && memory.faultEpoch != nullptr && memory.faultEpoch() != faultBefore) {
            device = 0u;
        } else if (device != 0u && (!wasQuiet || memory.faultEpoch == nullptr)) {
            pack->unquietConstants[constants / 64u].fetch_or(std::uint64_t{1} << (constants % 64u), std::memory_order_release);
            for (std::uint8_t i = 0; i < refsCount; ++i) {
                const auto place = pack->constantPages[refsBegin + i];
                pack->copiedUnquiet[place / 64u].fetch_or(std::uint64_t{1} << (place % 64u), std::memory_order_release);
            }
        }
    }
    pack->constants[constants] = {address, device, bytes, owned, refsCount, refsBegin};
    pack->places[constants] = 0u;
    return constants++;
}

Span Writer::notedPart(std::uint64_t address, std::uint64_t bytes) const {
    auto first = address + bytes;
    auto last = address;
    for (std::size_t index = 0; index < writeCount; ++index) {
        const auto& write = wantedWrites[index];
        if (write.address < address || write.address + write.bytes > address + bytes) continue;
        first = std::min(first, write.address);
        last = std::max(last, write.address + write.bytes);
    }
    return first < last ? Span{first, last - first} : Span{address, bytes};
}

void Writer::addKnown(const Resolve::ResolvedDraw& draw, Draw& entry, std::byte* words) {
    std::array<KnownWord, 2 * MaxKnown> placed;
    std::size_t placedCount = 0;
    entry.knownBegin = known;
    entry.writtenBegin = static_cast<std::uint8_t>(written);
    for (std::size_t stage = 0; stage < draw.stages.size(); ++stage) {
        const auto& held = draw.stages[stage];
        if (held.program.variant == nullptr) continue;
        const std::size_t many = held.program.variant->info.bindings.knownBufferCount;
        const bool prefers = many != 0u && prefersOwned(*held.program.result);
        for (std::size_t index = 0; index < many; ++index) {
            const auto& span = held.knownBuffers[index];
            const bool empty = span.address == 0u || span.bytes == 0u;
            const auto bytes = empty ? 0u : static_cast<std::uint32_t>(std::min<std::uint64_t>(span.bytes, 0xffffffffu));
            if (span.written && empty) {
                const std::array<std::uint32_t, KnownWords> none{};
                for (const auto first : layout.stages[stage].known) {
                    if (first == NoPlace) break;
                    std::memcpy(words + first + index * ShaderRecompiler::KnownBufferDwords * WordBytes, none.data(), sizeof(none));
                }
                continue;
            }
            if (span.written) {
                auto& target = pack->written[written++];
                target = {span.address, span.bytes, notedPart(span.address, span.bytes)};
                for (std::size_t place = 0; place < target.at.size() && layout.stages[stage].known[place] != NoPlace; ++place) {
                    target.at[place] = layout.stages[stage].known[place] + static_cast<std::uint32_t>(index * ShaderRecompiler::KnownBufferDwords * WordBytes);
                    const std::array<std::uint32_t, KnownWords> size{0u, 0u, bytes};
                    std::memcpy(words + target.at[place], size.data(), sizeof(size));
                }
                continue;
            }
            const auto constant = empty ? NoPlace : constantFor(span.address, bytes, prefers && !span.pointer);
            const auto device = empty ? facts.zero : pack->constants[constant].device;
            const std::array<std::uint32_t, KnownWords> value{static_cast<std::uint32_t>(device), static_cast<std::uint32_t>(device >> 32u), bytes};
            for (const auto first : layout.stages[stage].known) {
                if (first == NoPlace) break;
                const auto at = first + static_cast<std::uint32_t>(index * ShaderRecompiler::KnownBufferDwords * WordBytes);
                std::memcpy(words + at, value.data(), sizeof(value));
                if (empty) continue;
                if (device == 0u) pack->known[known++] = {at, constant};
                else placed[placedCount++] = {at, constant};
            }
        }
    }
    entry.copiedBegin = known;
    std::copy_n(placed.begin(), placedCount, pack->known.begin() + known);
    known += static_cast<std::uint32_t>(placedCount);
    entry.knownEnd = known;
    entry.writtenEnd = static_cast<std::uint8_t>(written);
}

void Writer::addRuns(std::uint32_t spansFrom, std::uint32_t readsFrom, std::uint32_t constantsFrom) {
    using DrawChain::Level;
    const auto first = pack->runs.begin() + runs;
    auto last = first;
    const auto add = [&](std::uint64_t address, std::uint64_t bytes, bool reads, bool settles, bool decodes) { *last++ = {address & ~(Page - 1u), alignUp(address + bytes, Page), reads, settles, decodes}; };
    for (auto at = spansFrom; at < spans; ++at) add(pack->spans[at].address, pack->spans[at].bytes, !pack->spans[at].vertex, pack->spans[at].bytes > DrawInputs::InputCopyLimitBytes, false);
    for (auto at = readsFrom; at < reads; ++at) add(pack->reads[at].address, pack->reads[at].bytes, true, pack->reads[at].level != Level::Ordered, pack->reads[at].decode);
    for (auto at = constantsFrom; at < constants; ++at) {
        const auto& constant = pack->constants[at];
        if (constant.device == 0u) add(constant.address, constant.bytes, true, constant.bytes > DrawInputs::KnownCopyLimitBytes, false);
    }
    std::sort(first, last, [](const Run& left, const Run& right) { return left.begin < right.begin; });
    auto kept = first;
    for (auto at = first; at != last; ++at) {
        if (kept != first && at->begin <= (kept - 1)->end && at->SameKind(*(kept - 1))) (kept - 1)->end = std::max((kept - 1)->end, at->end);
        else *kept++ = *at;
    }
    runs = static_cast<std::uint32_t>(kept - pack->runs.begin());
    for (auto at = first; at != kept; ++at) {
        pack->ranges[static_cast<std::size_t>(at - pack->runs.begin())] = {at->begin, at->end};
        if (at->reads) pack->readRuns[readRuns++] = {at->begin, at->end - at->begin};
    }
}

bool Writer::settles(std::uint64_t address, std::uint64_t bytes, bool asReader, Answer& out) const {
    const auto at = memory.settled(address, bytes, asReader);
    if (at != 0u) out.settled = std::min(out.settled, at);
    return at != 0u;
}

void Writer::answerRuns(const Draw& before, const Draw& entry, Answer& out) {
    static_assert(Pack::Runs <= 0x10000u);
    out.openRunsEnd = openRuns;
    for (auto at = before.runsEnd; at < entry.runsEnd; ++at) {
        const auto& run = pack->runs[at];
        const bool holds = (!run.settles || settles(run.begin, run.end - run.begin, true, out)) && (!run.decodes || memory.mapped(run.begin, run.end - run.begin));
        if (!holds) pack->openRuns[out.openRunsEnd++] = static_cast<std::uint16_t>(at);
    }
}

std::optional<Unanswered> Writer::answer(const Draw& before, const Draw& entry, Answer& out) {
    out = {};
    out.settled = ~std::uint64_t{0};
    answerRuns(before, entry, out);
    placedSpans.clear();
    for (auto at = before.spansEnd; at < entry.spansEnd; ++at) {
        const auto& span = pack->spans[at];
        if (span.aliased) return Unanswered::Aliased;
        auto& place = placedSpans.emplace_back();
        const bool holds = (span.bytes > DrawInputs::InputCopyLimitBytes || settles(span.address, span.bytes, true, out)) && memory.place(span.address, span.bytes, place);
        if (!holds) place = {};
    }
    placedConstants.clear();
    for (auto at = before.constantsEnd; at < entry.constantsEnd; ++at) {
        const auto& constant = pack->constants[at];
        auto& device = placedConstants.emplace_back(0u);
        if (constant.device != 0u) continue;
        DrawChain::Served place;
        const bool inPlace = constant.bytes > DrawInputs::KnownCopyLimitBytes || settles(constant.address, constant.bytes, false, out);
        if (inPlace && memory.place(constant.address, constant.bytes, place)) device = place.device;
    }
    for (std::uint32_t at = entry.inputsBegin; at < entry.inputsBegin + entry.vertexCount + (entry.indexed ? 1u : 0u); ++at) {
        const auto span = pack->inputs[at].span;
        const auto& place = span < before.spansEnd ? pack->served[span] : placedSpans[span - before.spansEnd];
        out.leavesInputs = out.leavesInputs || place.handle == 0u;
        if (place.handle != 0u && pack->spans[span].bytes <= DrawInputs::InputCopyLimitBytes) out.hasSmallPlacedInputs = true;
    }
    for (auto at = entry.knownBegin; at < entry.copiedBegin; ++at) {
        const auto constant = pack->known[at].constant;
        const auto device = constant < before.constantsEnd ? pack->places[constant] : placedConstants[constant - before.constantsEnd];
        out.leavesConstants = out.leavesConstants || device == 0u;
        if (device != 0u && pack->constants[constant].bytes <= DrawInputs::KnownCopyLimitBytes) out.hasSmallPlacedConstants = true;
    }
    return std::nullopt;
}

bool Writer::AnswerMemory(const Reference& reference) {
    if (pack == nullptr || reference.pack.get() != pack.get() || reference.index + 1u != draws || memory.settled == nullptr) return false;
    const auto refuse = [](Unanswered why) {
        tally().unanswered[static_cast<std::size_t>(why)].fetch_add(1u, std::memory_order_relaxed);
        return false;
    };
    const auto removals = memory.removals();
    const auto given = pack->answered.load(std::memory_order_relaxed);
    if (given != 0u && pack->removals != removals) return refuse(Unanswered::Removals);
    const auto before = reference.index != 0u ? pack->draws[reference.index - 1u] : Draw{};
    Answer out;
    if (const auto why = answer(before, pack->draws[reference.index], out)) return refuse(*why);
    if (memory.removals() != removals) return refuse(Unanswered::Removals);
    if (given == 0u) pack->removals = removals;
    ++answeredCount;
    if (out.openRunsEnd != openRuns) openRunsCount += out.openRunsEnd - openRuns;
    if (out.leavesInputs) ++leavesInputsCount;
    if (out.leavesConstants) ++leavesConstantsCount;
    openRuns = out.openRunsEnd;
    pack->answers[reference.index] = out;
    std::ranges::copy(placedSpans, pack->served.begin() + before.spansEnd);
    std::ranges::copy(placedConstants, pack->places.begin() + before.constantsEnd);
    pack->answered.store(given | (std::uint64_t{1} << reference.index), std::memory_order_release);
    return true;
}

Reference Writer::Add(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    const auto refuse = [](Refusal why) {
        tally().refusals[static_cast<std::size_t>(why)].fetch_add(1u, std::memory_order_relaxed);
        return Reference{};
    };
    const bool computes = draw.state == nullptr && IsDispatch(draw.operation.kind);
    if (!draw.complete || (draw.state == nullptr && !computes) || draw.stages.empty() || draw.stages.size() > MaxStages || !draw.readPages.prepared) return refuse(Refusal::Incomplete);
    if (!packsArguments(parameters)) return refuse(Refusal::Indirect);
    if (const auto why = writesOf(draw); why != Refusal::None) return refuse(why);
    if (!computes && !DrawChain::MeshFits(*draw.state, parameters)) return refuse(Refusal::Inputs);
    const auto allocations = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const ReadableEpochScope readableScope(allocations, GuestMemory::ForgetSerial());
    std::size_t many = 0;
    if (const auto why = knownOf(draw, many); why != Refusal::None) return refuse(why);
    if (const auto why = inputsOf(draw, parameters); why != Refusal::None) return refuse(why);
    const Arena::Visit visit(*seat);
    const bool joins = pack != nullptr && draws != Pack::Draws && facts.generation == arena.Generation() && pack->allocations == allocations && submission == draw.operation.submission && queue == draw.operation.queue &&
        (state == draw.state || (state != nullptr && !computes && DrawChain::SamePass(*state, *draw.state) == DrawChain::Miss::None));
    if (!joins) begin(draw, allocations);
    if (facts.generation == 0u) return refuse(Refusal::Off);
    if (!LayOut(draw, facts.alignment, layout)) return refuse(layout.unfit == Unfit::Push ? Refusal::PushWords : layout.unfit == Unfit::Words ? Refusal::ManyWords : layout.unfit == Unfit::Bindings ? Refusal::OtherBindings : Refusal::Words);
    if (!fits(draw, many)) {
        begin(draw, allocations);
        if (facts.generation == 0u) return refuse(Refusal::Off);
        if (!LayOut(draw, facts.alignment, layout) || !fits(draw, many)) return refuse(Refusal::Size);
    }
    auto& entry = pack->draws[draws];
    entry = {};
    pack->calls[draws] = {};
    pack->readBits[draws] = {};
    pagesFrom = pages;
    const auto spansFrom = spans;
    const auto readsFrom = reads;
    const auto constantsFrom = constants;
    addInputs(entry);
    entry.decodes = readsPageTable(draw);
    if (parameters.indirect.has_value()) addRead(parameters.indirect->arguments, parameters.indirect->RangeBytes(), DrawChain::Level::Ordered, false);
    if (computes && draw.operation.dispatch.indirect && draw.operation.dispatch.indirectAddress != 0u) addRead(draw.operation.dispatch.indirectAddress, DispatchArgumentBytes, DrawChain::Level::Ordered, false);
    entry.writesBegin = static_cast<std::uint8_t>(writes);
    for (std::size_t index = 0; index < writeCount; ++index) {
        const auto& write = wantedWrites[index];
        pack->writes[writes++] = write;
        addRead(write.address, write.bytes, DrawChain::Level::Ordered, false);
    }
    entry.writesEnd = static_cast<std::uint8_t>(writes);
    if (parameters.indexed && draw.state->stages.mesh.has_value()) addRead(parameters.indexAddress, std::uint64_t{parameters.indexCount} * parameters.indexSize, DrawChain::Level::Ordered, false);
    for (const auto& [address, bytes] : draw.readPages.others) addRead(address, bytes, DrawChain::Level::Ordered, false);
    for (const auto& [address, bytes] : draw.readPages.decode) addRead(address, bytes, entry.decodes ? DrawChain::Level::Current : DrawChain::Level::Ordered, entry.decodes);
    auto* const words = pack->data.data() + data;
    FillWords(draw, layout, {words, layout.Bytes()});
    addKnown(draw, entry, words);
    addRuns(spansFrom, readsFrom, constantsFrom);
    entry.dataBegin = data;
    entry.pushBytes = layout.pushBytes;
    entry.wordBytes = layout.wordBytes;
    entry.layout = layout.key;
    entry.computeShape = computes ? DrawChain::ComputeShapeOf(draw) : 0u;
    entry.step = draw.operation.barrierEpoch;
    entry.spansEnd = spans;
    entry.readsEnd = reads;
    entry.pagesEnd = pages;
    entry.constantsEnd = constants;
    entry.chunksEnd = chunks;
    entry.runsEnd = runs;
    entry.readRunsEnd = readRuns;
    data = static_cast<std::uint32_t>(alignUp(data + layout.Bytes(), LineBytes));
    if (std::exchange(copied, false)) std::atomic_thread_fence(std::memory_order_release);
    pack->ready.store(++draws, std::memory_order_release);
    return {pack, draws - 1u};
}

bool Writer::NoteCall(const Reference& reference, const std::shared_ptr<const Resolve::ResolvedDraw>& draw, const Pm4::DrawParameters& parameters) {
    if (pack == nullptr || reference.pack.get() != pack.get()) return false;
    const auto before = std::exchange(called, draw);
    const auto last = std::exchange(calledAt, reference.index);
    const auto& facts = draw->operation.structure;
    const auto& entry = pack->draws[reference.index];
    auto& call = pack->calls[reference.index];
    call = {parameters.indexCount, parameters.instanceCount, parameters.firstVertex, parameters.firstInstance, parameters.indexed ? parameters.indexSize : 0u, facts.position, facts.run, facts.Present() ? facts.key : reinterpret_cast<std::uintptr_t>(draw->lanePlan.get())};
    if (draw->state == nullptr || draw->state->stages.mesh.has_value() || draw->state->stages.tessellation.has_value() || draw->aheadPipeline.Get() == nullptr) return false;
    call.plain = !parameters.indirect.has_value() && entry.writesBegin == entry.writesEnd && entry.writtenBegin == entry.writtenEnd;
    call.writtenPlain = !parameters.indirect.has_value() && !call.plain;
    if ((!call.plain && !call.writtenPlain) || before == nullptr || last + 1u != reference.index || (!pack->calls[last].plain && !pack->calls[last].writtenPlain)) return false;
    const auto& first = pack->draws[last];
    call.follows = first.step == entry.step && first.layout == entry.layout && first.decodes == entry.decodes && DrawChain::DiffersInData(*before, *draw);
    return call.follows;
}

Reference Add(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    return Chosen() == DrawChain::Mode::Off ? Reference{} : threadWriter().Add(draw, parameters);
}

bool NoteCall(const Reference& reference, const std::shared_ptr<const Resolve::ResolvedDraw>& draw, const Pm4::DrawParameters& parameters) {
    return reference && draw != nullptr && threadWriter().NoteCall(reference, draw, parameters);
}

bool TakesDispatch(const Resolve::ResolvedDraw& dispatch) {
    if (Chosen() == DrawChain::Mode::Off || DrawChain::ShortDispatches() == DrawChain::Mode::Off || !IsDispatch(dispatch.operation.kind)) return false;
    return dispatch.complete && dispatch.stages.size() == 1u && dispatch.stages.front().tableMap == nullptr && std::ranges::none_of(dispatch.stages.front().deferredImages, [](const auto& image) {
        return (image.request.flags & Heap::RequestFlag::Storage) != 0u && (!DrawChain::ShortStores() || (image.request.flags & Heap::RequestFlag::Atomic64) != 0u);
    });
}

Reference AddDispatch(const Resolve::ResolvedDraw& dispatch) {
    static const Pm4::DrawParameters none = [] {
        Pm4::DrawParameters parameters{};
        parameters.indexed = false;
        return parameters;
    }();
    return dispatch.readPages.prepared && TakesDispatch(dispatch) ? threadWriter().Add(dispatch, none) : Reference{};
}

bool AnswersBlocks() {
    static const bool answers = [] {
        const char* const value = std::getenv("APS5_RECODE_BLOCK_ANSWERS");
        return ChecksBlocks() && (value == nullptr || std::string_view(value) != "0");
    }();
    return answers;
}

bool AnswerMemory(const Reference& reference) {
    return reference && AnswersBlocks() && threadWriter().AnswerMemory(reference);
}

void Close() {
    if (Chosen() != DrawChain::Mode::Off) threadWriter().Close();
}

void CollectTouches(const Reference& reference, Resolve::ResolvedDraw& draw) {
    const auto& pack = *reference.pack;
    const auto& entry = pack.draws[reference.index];
    auto& list = draw.touches;
    list.Clear();
    const auto add = [&](const auto* first, std::size_t count, std::uint64_t most = TouchedDataBytes) { list.Add(reinterpret_cast<std::uintptr_t>(first), count * sizeof(*first), most); };
    add(&entry, 1u);
    add(&pack.calls[reference.index], 1u);
    add(pack.inputs.data() + entry.inputsBegin, entry.vertexCount + (entry.indexed ? 1u : 0u));
    add(pack.known.data() + entry.knownBegin, entry.copiedBegin - entry.knownBegin);
    add(pack.data.data() + entry.dataBegin, alignUp(entry.pushBytes, WordsAlignment) + entry.wordBytes);
    for (const auto& stage : draw.stages) {
        add(&stage.program.codeAddress, 1u);
        add(&stage.owners, 1u);
        add(stage.owners.data(), stage.owners.size());
    }
    for (auto at = entry.knownBegin; at < entry.copiedBegin; ++at) {
        const auto& constant = pack.constants[pack.known[at].constant];
        list.Add(constant.address, constant.bytes, TouchedConstantBytes);
    }
}

std::string WriterLine() {
    static SrwMutex mutex;
    static std::array<std::uint64_t, 14 + static_cast<std::size_t>(Refusal::Count) + static_cast<std::size_t>(Unanswered::Count)> before{};
    std::lock_guard lock(mutex);
    auto& shared = tally();
    std::size_t next = 0;
    const auto since = [&](const std::atomic<std::uint64_t>& total) {
        const auto now = total.load(std::memory_order_relaxed);
        return static_cast<unsigned long long>(now - std::exchange(before[next++], now));
    };
    const auto packed = since(shared.packs);
    const auto draws = since(shared.draws);
    const auto spans = since(shared.spans);
    const auto reads = since(shared.reads);
    const auto pages = since(shared.pages);
    const auto copies = since(shared.copies);
    const auto bytes = since(shared.copiedBytes);
    const auto large = since(shared.large);
    const auto unplain = since(shared.unplain);
    const auto full = since(shared.full);
    char text[512];
    std::snprintf(text, sizeof(text), "[recode-draw-packs] %llu packs of %llu draws with %llu inputs, %llu reads and %llu pages of constants; %llu constants copied ahead (%.1f MiB), left to the recorder %llu large, %llu on GPU or unreadable pages, %llu without room; chunks free %zu, at least %zu", packed, draws, spans, reads, pages, copies, static_cast<double>(bytes) / 1048576.0, large, unplain, full, Arena::Get().Free(), Arena::Get().Lowest());
    std::string line = text;
    bool any = false;
    for (std::size_t index = 0; index < shared.refusals.size(); ++index) {
        const auto count = since(shared.refusals[index]);
        if (count == 0u) continue;
        line += any ? ", " : "; not packed because ";
        line += RefusalName(static_cast<Refusal>(index));
        line += ' ';
        line += std::to_string(count);
        any = true;
    }
    line += "; memory of " + std::to_string(since(shared.answered)) + " draws answered ahead, open in it";
    line += " " + std::to_string(since(shared.openRuns)) + " ranges, inputs of " + std::to_string(since(shared.leavesInputs)) + " and constants of " + std::to_string(since(shared.leavesConstants)) + " draws; not answered because of";
    for (std::size_t index = 0; index < shared.unanswered.size(); ++index) {
        const auto count = since(shared.unanswered[index]);
        if (count != 0u) line += " " + std::string(UnansweredName(static_cast<Unanswered>(index))) + " " + std::to_string(count);
    }
    return line;
}

bool TouchedBy(const Pack& pack, std::uint32_t draws, std::span<const std::pair<std::uint64_t, std::uint64_t>> changes) {
    if (draws == 0u) return true;
    const auto touched = [&](std::uint64_t begin, std::uint64_t end) {
        return begin < end && std::ranges::any_of(changes, [&](const auto& change) { return change.first < end && begin < change.second; });
    };
    const auto& last = pack.draws[draws - 1u];
    const auto any = [&](const auto& ranges, std::size_t count) { return std::any_of(ranges.begin(), ranges.begin() + static_cast<std::ptrdiff_t>(count), [&](const auto& range) { return touched(range.address, range.address + range.bytes); }); };
    return std::any_of(pack.runs.begin(), pack.runs.begin() + last.runsEnd, [&](const Run& run) { return touched(run.begin, run.end); }) || any(pack.pages, last.pagesEnd) || any(pack.writes, last.writesEnd) || any(pack.written, last.writtenEnd);
}

bool ChecksBlocks() {
    static const bool checks = [] {
        const char* const value = std::getenv("APS5_RECODE_BLOCK_CHECKS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return checks;
}

std::string_view UnansweredName(Unanswered why) {
    static constexpr std::array<std::string_view, static_cast<std::size_t>(Unanswered::Count)> names{"aliased input", "memory given up"};
    return names[static_cast<std::size_t>(why)];
}

std::string_view BlockStopName(BlockStop stop) {
    static constexpr std::array<std::string_view, static_cast<std::size_t>(BlockStop::Count)> names{"input", "aliased input", "changed memory", "pass target", "ghost", "unsaved image", "upload", "queued store", "unmapped page", "no mirror place"};
    return names[static_cast<std::size_t>(stop)];
}

std::string Line(const Counts& now, const Counts& before) {
    const auto of = [&](std::uint64_t Counts::*member) { return static_cast<unsigned long long>(now.*member - before.*member); };
    char text[640];
    std::snprintf(text, sizeof(text), "[recode-draw-pack] %llu draws from packs with %llu checks, %llu of them split, %llu packs checked draw by draw, %llu packs older than the memory their draws need, %llu changed pages of constants, %llu draws from before a change of the memory map, %llu of another layout, %llu left to the usual checks; constants placed by the recorder %llu, used again %llu; left to the encoder thread %llu draws in %llu blocks", of(&Counts::packed), of(&Counts::checks), of(&Counts::split), of(&Counts::alone), of(&Counts::older), of(&Counts::changed), of(&Counts::remapped), of(&Counts::unusable), of(&Counts::left), of(&Counts::placed), of(&Counts::repeated), of(&Counts::blockDraws), of(&Counts::blocks));
    std::string line = text;
    line += "; constants copied again in place " + std::to_string(of(&Counts::renewed));
    line += "; " + std::to_string(of(&Counts::keptMapped)) + " blocks kept over a change of the memory map elsewhere; " + std::to_string(of(&Counts::whole)) + " blocks checked whole with " + std::to_string(of(&Counts::wholeRanges)) + " ranges, of them " + std::to_string(of(&Counts::taken)) + " with changed memory; " + std::to_string(of(&Counts::answered)) + " blocks answered ahead (" + std::to_string(of(&Counts::openRuns)) + " ranges open, " + std::to_string(of(&Counts::answeredConstants)) + " with constants left), " + std::to_string(of(&Counts::unanswered)) + " not answered, " + std::to_string(of(&Counts::answersOutdated)) + " outdated; left to the check by range because of";
    for (std::size_t index = 0; index < now.stops.size(); ++index) {
        if (const auto count = now.stops[index] - before.stops[index]; count != 0u) line += " " + std::string(BlockStopName(static_cast<BlockStop>(index))) + " " + std::to_string(count);
    }
    bool any = false;
    for (std::size_t index = 1; index < now.misses.size(); ++index) {
        const auto count = now.misses[index] - before.misses[index];
        if (count == 0u) continue;
        line += any ? ", " : "; checks that missed ";
        line += DrawChain::MissName(static_cast<DrawChain::Miss>(index));
        line += ' ';
        line += std::to_string(count);
        any = true;
    }
    if (now.compared != before.compared || now.differed != before.differed) {
        std::snprintf(text, sizeof(text), "; compared %llu, differed %llu", of(&Counts::compared), of(&Counts::differed));
        line += text;
    }
    return line;
}

}
