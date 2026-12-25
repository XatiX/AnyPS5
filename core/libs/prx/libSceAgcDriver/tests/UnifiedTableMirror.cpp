#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include "ImageTableAbi.hpp"
#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <atomic>
#include <cstring>
#include <set>
#include <thread>
#include <vector>

using namespace AgcDriver::Unified;
using namespace AgcDriver::Unified::Heap;
namespace Abi = ShaderRecompiler::ImageTableAbi;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

class FakeDevice final : public HeapDevice {
public:
    void WriteImage(std::uint32_t, std::uint32_t, std::uint64_t, std::uint32_t) override {}
    void WriteSampler(std::uint32_t, std::uint64_t) override {}
};

struct Fixture {
    explicit Fixture(std::uint32_t imageSlots = 16u) : table(device, imageSlots, 8u, 4u) {}
    FakeDevice device;
    SlotTable table;
    Events::ChangeLog shared;
    Events::ChangeLog imageLog;
    Memo memo{shared, imageLog};
    std::map<std::uint32_t, std::shared_ptr<const void>> textures;
    std::shared_ptr<const void> samplerOwner = std::make_shared<int>(0);
    Refill refill{table, memo,
                  [this](const SlotRequest& request) -> std::optional<ResolvedImage> {
                      auto& owner = textures[request.words[0]];
                      if (owner == nullptr) owner = std::make_shared<int>(0);
                      return ResolvedImage{{0x1000u + request.words[0], 1u, owner}, {0x300000000ull + request.words[0] * Events::RegionBytes, 0x1000}};
                  },
                  [this](const SlotRequest& request) -> std::optional<ResolvedSampler> {
                      if (request.words[0] == 0u) return std::nullopt;
                      return ResolvedSampler{0x9000u + request.words[0] + ((request.flags & RequestFlag::Point) != 0u ? 0x100u : 0u) + ((request.flags & RequestFlag::Compare) != 0u ? 0x200u : 0u), samplerOwner};
                  }};
    Tables::TableMirror mirror{refill, shared, imageLog};
};

ShaderRecompiler::ImageTableElement Element(std::uint32_t word, ShaderRecompiler::DescriptorBindingKind kind = static_cast<ShaderRecompiler::DescriptorBindingKind>(FirstImageKind)) {
    ShaderRecompiler::ImageTableElement element;
    element.words[0] = word;
    element.words[1] = 1u;
    element.words[3] = 0xa0000000u;
    element.kind = kind;
    return element;
}

std::shared_ptr<ShaderRecompiler::ResolvedImageTables> Tables(std::vector<std::uint32_t> words) {
    auto tables = std::make_shared<ShaderRecompiler::ResolvedImageTables>();
    tables->map.assign(Abi::HeaderWords + 4u, 7u);
    tables->map[Abi::HeaderElementBase] = 0u;
    for (const auto word : words) tables->elements.push_back(Element(word));
    tables->map[Abi::HeaderElementCount] = static_cast<std::uint32_t>(tables->elements.size());
    tables->map[Abi::HeaderSamplerCount] = 0u;
    return tables;
}

void testMirrorAppendsSlots() {
    Fixture fixture;
    const auto tables = Tables({1u, 2u, 0u});
    tables->elements[2].words[1] = 0u;
    std::string reason;
    const auto mirror = fixture.mirror.Build(tables, reason);
    Expect(mirror != nullptr, "a sampled table mirrors");
    if (mirror == nullptr) return;
    const auto base = mirror->map[Abi::HeaderElementBase];
    Expect(base == tables->map.size(), "the element base points past the resolved map");
    Expect(mirror->map.size() == tables->map.size() + 3u, "one slot word per element");
    Expect(mirror->map[base] == 1u && mirror->map[base + 1u] == 2u, "active elements read their heap slots");
    Expect(mirror->map[base + 2u] == 0u, "an inactive element reads the placeholder slot");
    Expect(std::equal(tables->map.begin() + Abi::HeaderElementCount, tables->map.end(), mirror->map.begin() + Abi::HeaderElementCount), "the rest of the map is kept");
}

void testMirrorReusedForSameTables() {
    Fixture fixture;
    const auto tables = Tables({1u, 2u});
    std::string reason;
    const auto first = fixture.mirror.Build(tables, reason);
    const auto second = fixture.mirror.Build(tables, reason);
    Expect(first != nullptr && first == second, "the same tables with the same slots reuse the mirror");
    Expect(fixture.mirror.Counts().built == 1u && fixture.mirror.Counts().unchanged == 1u && fixture.mirror.Counts().elements == 2u, "an unchanged mirror is reused without a refill");
    const auto other = fixture.mirror.Build(Tables({3u, 4u}), reason);
    Expect(other != nullptr && other->id != first->id, "different tables build a new mirror");
}

void testWritesToElementImagesRefill() {
    Fixture fixture;
    const auto tables = Tables({1u, 2u});
    std::string reason;
    std::vector<ImageUse> uses;
    const auto first = fixture.mirror.Build(tables, reason, &uses);
    Expect(first != nullptr && uses.size() == 2u, "a built mirror reports one use per element image");
    uses.clear();
    static_cast<void>(fixture.mirror.Build(tables, reason, &uses));
    Expect(uses.size() == 2u && fixture.mirror.Counts().unchanged == 1u, "an unchanged mirror reports the same uses");
    static_cast<void>(fixture.imageLog.Note(0x300000000ull + 2u * Events::RegionBytes, 0x100));
    const auto again = fixture.mirror.Build(tables, reason);
    Expect(again == first && fixture.mirror.Counts().reused == 1u && fixture.mirror.Counts().elements == 3u && fixture.mirror.Counts().kept == 1u, "a write to an element image refills that element alone");
    static_cast<void>(fixture.shared.Note(0x400000000ull, 0x100));
    static_cast<void>(fixture.mirror.Build(tables, reason));
    Expect(fixture.mirror.Counts().unchanged == 2u, "a write elsewhere keeps the mirror unchanged");
}

void testNewTablesInheritTheirPredecessor() {
    Fixture fixture;
    std::string reason;
    const auto first = fixture.mirror.Build(Tables({1u, 2u, 3u}), reason);
    const auto same = fixture.mirror.Build(Tables({1u, 2u, 3u}), reason);
    Expect(first != nullptr && same == first, "new tables with the same map and elements keep the mirror");
    Expect(fixture.mirror.Counts().inherited == 1u && fixture.mirror.Counts().kept == 3u && fixture.mirror.Counts().elements == 3u, "their elements keep the predecessor's slots without a refill");
    const auto changed = fixture.mirror.Build(Tables({1u, 4u, 3u}), reason);
    Expect(changed != nullptr && changed->id != first->id, "a changed element builds a new mirror");
    Expect(fixture.mirror.Counts().elements == 4u && fixture.mirror.Counts().kept == 5u, "only the changed element is filled");
    if (changed == nullptr) return;
    const auto base = changed->map[Abi::HeaderElementBase];
    const auto firstBase = first->map[Abi::HeaderElementBase];
    Expect(changed->map[base] == first->map[firstBase] && changed->map[base + 2u] == first->map[firstBase + 2u] && changed->map[base + 1u] != first->map[firstBase + 1u], "kept elements keep their slots and the new one takes another slot");
    const auto shrunk = fixture.mirror.Build(Tables({1u, 2u}), reason);
    Expect(shrunk != nullptr && shrunk->lineage == first->lineage && fixture.mirror.Counts().inherited == 3u, "a shrinking table with the same shape inherits and keeps lineage");
    if (shrunk != nullptr) {
        const auto shrunkBase = shrunk->map[Abi::HeaderElementBase];
        Expect(shrunk->map[shrunkBase] == first->map[firstBase], "shrinking keeps unchanged elements");
    }
    auto other = Tables({1u, 2u});
    other->map[Abi::HeaderTableCount] = 8u;
    static_cast<void>(fixture.mirror.Build(other, reason));
    Expect(fixture.mirror.Counts().inherited == 3u, "a table with another shape does not inherit");
}

void testSpansCoalesce() {
    const std::vector<ImageUse> uses{{{0x2000u, 0x1000u}, false}, {{0x1000u, 0x1000u}, false}, {{0x8000u, 0x100u}, false}, {{0x2800u, 0x1000u}, false}};
    const auto spans = Tables::CoalescedSpans(uses);
    Expect(spans.size() == 2u && spans[0] == std::pair<std::uint64_t, std::uint64_t>{0x1000u, 0x3800u} && spans[1].first == 0x8000u, "touching and overlapping spans merge in address order");
}

void testUsesAreCoalescedSpans() {
    Fixture fixture;
    const auto tables = Tables({1u, 2u});
    tables->elements.push_back(Element(1u));
    tables->elements.back().words[1] = 2u;
    tables->map[Abi::HeaderElementCount] = static_cast<std::uint32_t>(tables->elements.size());
    std::string reason;
    std::vector<ImageUse> uses;
    static_cast<void>(fixture.mirror.Build(tables, reason, &uses));
    Expect(uses.size() == 2u && uses[0].memory.address < uses[1].memory.address && !uses[0].write, "elements over the same memory report one sampled use");
}

void testBoundedSpansMergeSmallestGaps() {
    using Range = std::pair<std::uint64_t, std::uint64_t>;
    const std::vector<Range> spans{{0x1000u, 0x2000u}, {0x2100u, 0x3000u}, {0x9000u, 0xa000u}, {0xa400u, 0xb000u}};
    const auto two = Tables::BoundedSpans(spans, 2u);
    Expect(two.size() == 2u && two[0] == Range{0x1000u, 0x3000u} && two[1] == Range{0x9000u, 0xb000u}, "the smallest gaps merge first");
    const auto one = Tables::BoundedSpans(spans, 1u);
    Expect(one.size() == 1u && one[0] == Range{0x1000u, 0xb000u}, "one span covers them all");
    Expect(Tables::BoundedSpans(spans, 8u) == spans, "spans within the limit are kept");
}

void testChangedSpanRefillsInPlace() {
    Fixture fixture;
    const auto tables = Tables({1u, 2u, 3u});
    std::string reason;
    std::vector<ImageUse> uses;
    const auto first = fixture.mirror.Build(tables, reason, &uses);
    static_cast<void>(fixture.imageLog.Note(0x300000000ull + 3u * Events::RegionBytes, 0x100));
    uses.clear();
    const auto again = fixture.mirror.Build(tables, reason, &uses);
    Expect(again == first && fixture.mirror.Counts().inPlace == 1u, "a changed span refills the cached entry in place");
    Expect(fixture.mirror.Counts().elements == 4u && fixture.mirror.Counts().kept == 2u, "only the element over the changed span is filled again");
    Expect(uses.size() == 3u, "the refilled entry reports its uses");
    static_cast<void>(fixture.mirror.Build(tables, reason));
    Expect(fixture.mirror.Counts().unchanged == 1u, "the refilled entry is unchanged afterwards");
}

void testInheritedTablesTakeOverTheirPredecessor() {
    Fixture fixture;
    std::string reason;
    std::vector<ImageUse> uses;
    const auto first = fixture.mirror.Build(Tables({1u, 2u, 3u}), reason);
    static_cast<void>(fixture.imageLog.Note(0x300000000ull + 3u * Events::RegionBytes, 0x100));
    const auto next = fixture.mirror.Build(Tables({1u, 2u, 3u}), reason, &uses);
    Expect(next == first && fixture.mirror.Counts().inherited == 1u && fixture.mirror.Counts().inPlace == 1u, "new tables over a released predecessor take over its entry");
    Expect(fixture.mirror.Counts().elements == 4u && fixture.mirror.Counts().kept == 2u, "only the element over the changed span is filled again");
    Expect(fixture.mirror.Size() == 1u && uses.size() == 3u, "the released entry is moved, not copied");
    const auto live = Tables({1u, 2u, 3u});
    const auto held = fixture.mirror.Build(live, reason);
    const auto changed = fixture.mirror.Build(Tables({1u, 5u, 3u}), reason);
    Expect(changed != nullptr && changed != held && fixture.mirror.Counts().elements == 5u, "a differing request is filled and builds a new mirror");
    Expect(fixture.mirror.Size() == 2u && fixture.mirror.Build(live, reason) == held, "a live predecessor keeps its own entry");
}

void testQuietRegionsSkipSpanQueries() {
    Fixture fixture;
    const auto tables = Tables({1u, 2u});
    std::string reason;
    static_cast<void>(fixture.mirror.Build(tables, reason));
    const auto before = fixture.shared.Counts().queries + fixture.imageLog.Counts().queries;
    static_cast<void>(fixture.shared.Note(0x400000000ull + 0x100000000ull, 0x100));
    static_cast<void>(fixture.mirror.Build(tables, reason));
    Expect(fixture.mirror.Counts().unchanged == 1u, "a write in another region keeps the mirror unchanged");
    Expect(fixture.shared.Counts().queries + fixture.imageLog.Counts().queries == before, "quiet regions answer without a query per span");
}

void testNearbyWriteIsScannedOnce() {
    Fixture fixture;
    const auto tables = Tables({1u, 2u});
    std::string reason;
    const auto first = fixture.mirror.Build(tables, reason);
    const auto queries = [&] { return fixture.shared.Counts().queries + fixture.imageLog.Counts().queries; };
    static_cast<void>(fixture.imageLog.Note(0x300000000ull + Events::RegionBytes + 0x20000u, 0x100));
    const auto before = queries();
    Expect(fixture.mirror.Build(tables, reason) == first && fixture.mirror.Counts().unchanged == 1u, "a write beside the element images keeps the mirror unchanged");
    const auto scanned = queries();
    Expect(scanned > before && scanned - before <= 2u, "only the span in the written region is queried");
    Expect(fixture.mirror.Build(tables, reason) == first && queries() == scanned, "the next build does not query the same write again");
}

void testOutsideCutsHoles() {
    const auto pieces = Tables::Outside({0x1000u, 0x5000u}, {{0x4000u, 0x6000u}, {0x2000u, 0x3000u}, {0x8000u, 0x9000u}});
    Expect(pieces.size() == 2u && pieces[0] == std::pair<std::uint64_t, std::uint64_t>{0x1000u, 0x2000u} && pieces[1] == std::pair<std::uint64_t, std::uint64_t>{0x3000u, 0x4000u}, "holes are cut out of the span in address order");
    Expect(Tables::Outside({0x1000u, 0x2000u}, {{0x0u, 0x3000u}}).empty(), "a span inside a hole leaves nothing");
    Expect(Tables::Outside({0x1000u, 0x2000u}, {}).size() == 1u, "a span without holes is kept whole");
}

void testMirrorRefusesStorage() {
    Fixture fixture;
    std::string reason;
    auto storage = Tables({1u, 2u});
    storage->elements[0].kind = static_cast<ShaderRecompiler::DescriptorBindingKind>(LastSampledKind + 1u);
    std::vector<ImageUse> uses;
    Expect(fixture.mirror.Build(storage, reason, &uses) != nullptr, "storage tables mirror");
    Expect(std::ranges::count_if(uses, [](const ImageUse& use) { return use.write && use.memory.address == 0x300000000ull + Events::RegionBytes; }) == 1, "a storage element reports its memory as written");
    Expect(std::ranges::none_of(uses, [](const ImageUse& use) { return use.write && use.memory.address == 0x300000000ull + 2u * Events::RegionBytes; }), "a sampled element is not reported written");
    auto miscounted = Tables({1u});
    miscounted->samplers.push_back({});
    Expect(fixture.mirror.Build(miscounted, reason) == nullptr && reason == "image table header disagrees with its elements", "a header that does not count the samplers is refused");
    Expect(fixture.mirror.Build(nullptr, reason) == nullptr, "missing tables are refused");
}

void testMirrorAppendsSamplerSlots() {
    Fixture fixture;
    auto tables = Tables({1u, 2u});
    for (std::uint32_t variant = 0; variant < 4u; ++variant) {
        ShaderRecompiler::ImageTableSamplerElement sampler;
        sampler.words[0] = 5u;
        sampler.compare = variant >= 2u;
        sampler.point = (variant & 1u) != 0u;
        tables->samplers.push_back(sampler);
    }
    tables->map[Abi::HeaderSamplerCount] = 4u;
    std::string reason;
    const auto mirror = fixture.mirror.Build(tables, reason);
    Expect(mirror != nullptr, "a table with samplers mirrors");
    if (mirror == nullptr) return;
    const auto base = mirror->map[Abi::HeaderElementBase];
    Expect(mirror->map.size() == tables->map.size() + 6u, "one slot word per image element and per sampler variant");
    Expect(mirror->map[base] == 1u && mirror->map[base + 1u] == 2u, "image slots come first");
    const auto samplers = base + mirror->map[Abi::HeaderElementCount];
    std::set<std::uint32_t> distinct;
    for (std::uint32_t variant = 0; variant < 4u; ++variant) distinct.insert(mirror->map[samplers + variant]);
    Expect(distinct.size() == 4u, "each sampler variant reads its own heap slot after the image slots");
    auto failing = Tables({1u});
    failing->samplers.push_back({});
    failing->map[Abi::HeaderSamplerCount] = 1u;
    Expect(fixture.mirror.Build(failing, reason) == nullptr && reason == "sampler lookup failed", "a sampler that cannot be created refuses the table");
}

void testReleasedTablesAreDropped() {
    constexpr auto floor = static_cast<std::uint32_t>(AgcDriver::Unified::Tables::MirrorPruneFloor);
    Fixture fixture;
    std::string reason;
    for (std::uint32_t round = 0; round < 4u * floor; ++round) {
        static_cast<void>(fixture.mirror.Build(Tables({1u + round % 3u, 2u, 3u}), reason));
    }
    Expect(fixture.mirror.Size() < floor, "entries of released tables do not pile up");
    Expect(fixture.mirror.Counts().inherited == 4u * floor - 1u, "each new table still inherits from the last one");
    const auto held = Tables({7u, 8u});
    const auto first = fixture.mirror.Build(held, reason);
    for (std::uint32_t round = 0; round < 2u * floor; ++round) {
        static_cast<void>(fixture.mirror.Build(Tables({1u, 2u, 3u}), reason));
    }
    Expect(fixture.mirror.Build(held, reason) == first && fixture.mirror.Counts().unchanged != 0u, "live tables keep their entry");
}

void testElementIndexAtAddressAndChanged() {
    Events::ChangeLog shared;
    Events::ChangeLog images;
    Tables::ElementIndex index;
    const std::vector<Heap::Span> memory{
        {0x100000000ull, 0x2000u},
        {0x200000000ull, 0x4000u},
        {0x100000000ull, 0x1000u},
        {0u, 0u},
    };
    index.Build(memory);
    std::vector<std::uint32_t> found;
    index.AtAddress(0x100000000ull, found);
    Expect(found.size() == 2u && found[0] == 0u && found[1] == 2u, "AtAddress returns every element at that exact base address");
    found.clear();
    index.AtAddress(0x200000000ull, found);
    Expect(found.size() == 1u && found[0] == 1u, "AtAddress finds the second span");
    found.clear();
    index.AtAddress(0x100001000ull, found);
    Expect(found.empty(), "AtAddress ignores interior addresses that are not an element base");
    found.clear();
    index.AtAddress(0x500000000ull, found);
    Expect(found.empty(), "AtAddress returns empty for unindexed addresses");
    const auto sharedStamp = shared.Serial();
    const auto imagesStamp = images.Serial();
    static_cast<void>(images.Note(0x200001000ull, 0x100u));
    std::vector<std::uint32_t> candidates;
    index.Changed(shared, sharedStamp, images, imagesStamp, found, candidates);
    Expect(found.size() == 1u && found[0] == 1u, "6-arg Changed reports only the touched element");
}

void testElementIndexUpdateFollowsMovedElements() {
    Events::ChangeLog shared;
    Events::ChangeLog images;
    Tables::ElementIndex index;
    std::vector<Heap::Span> memory;
    for (std::uint64_t element = 0; element < 32u; ++element) memory.push_back({0x100000000ull + element * 0x10000u, 0x1000u});
    index.Build(memory);
    memory[5] = {0x180000000ull, 0x2000u};
    const std::vector<std::size_t> positions{5u};
    index.Update(memory, positions);
    std::vector<std::uint32_t> found;
    index.AtAddress(0x180000000ull, found);
    Expect(found.size() == 1u && found[0] == 5u, "AtAddress finds a moved element at its new address");
    found.clear();
    index.AtAddress(0x100050000ull, found);
    Expect(found.empty(), "AtAddress no longer finds a moved element at its old address");
    memory[5] = {0x190000000ull, 0x2000u};
    index.Update(memory, positions);
    found.clear();
    index.AtAddress(0x180000000ull, found);
    Expect(found.empty(), "AtAddress removes an element's prior moved address after a second move");
    found.clear();
    index.AtAddress(0x190000000ull, found);
    Expect(found.size() == 1u && found[0] == 5u, "AtAddress tracks an element across repeated moves");
    memory[5] = {0x180000000ull, 0x2000u};
    index.Update(memory, positions);
    const auto sharedStamp = shared.Serial();
    const auto imagesStamp = images.Serial();
    static_cast<void>(shared.Note(0x180001000ull, 0x10u));
    std::vector<std::uint32_t> candidates;
    found.clear();
    index.Changed(shared, sharedStamp, images, imagesStamp, found, candidates);
    Expect(found.size() == 1u && found[0] == 5u, "Changed reports a moved element written at its new address");
    const auto secondStamp = shared.Serial();
    static_cast<void>(shared.Note(0x100050000ull, 0x10u));
    found.clear();
    index.Changed(shared, secondStamp, images, imagesStamp, found, candidates);
    Expect(found.empty(), "Changed ignores a write to a moved element's old address");
    static_cast<void>(shared.Note(0x100060000ull, 0x10u));
    const auto thirdStamp = secondStamp;
    found.clear();
    index.Changed(shared, thirdStamp, images, imagesStamp, found, candidates);
    Expect(found.size() == 1u && found[0] == 6u, "Changed still reports unmoved elements");
}

void testInheritedTablesMatchShiftedAndAlternating() {
    Fixture fixture(512u);
    std::string reason;
    std::vector<std::uint32_t> wordsA;
    for (std::uint32_t i = 1u; i <= 100u; ++i) wordsA.push_back(i);
    const auto tableA1 = fixture.mirror.Build(Tables(wordsA), reason);
    Expect(tableA1 != nullptr, "initial 100-element table mirrors");
    std::vector<std::uint32_t> wordsShifted{999u};
    wordsShifted.insert(wordsShifted.end(), wordsA.begin(), wordsA.end());
    const auto tableShifted = fixture.mirror.Build(Tables(wordsShifted), reason);
    Expect(tableShifted != nullptr && tableShifted->lineage == tableA1->lineage && fixture.mirror.Counts().inherited == 1u, "shifted 101-element table inherits by content and keeps lineage");
    Expect(fixture.mirror.Counts().kept == 100u && fixture.mirror.Counts().elements == 101u, "shifted table only fills the inserted element");
    std::vector<std::uint32_t> wordsB;
    for (std::uint32_t i = 1001u; i <= 1100u; ++i) wordsB.push_back(i);
    const auto tableB = fixture.mirror.Build(Tables(wordsB), reason);
    Expect(tableB != nullptr && tableB->lineage != tableA1->lineage && fixture.mirror.Counts().inherited == 1u, "disjoint table with same shape gets its own lineage");
    wordsA[0] = 500u;
    const auto tableA2 = fixture.mirror.Build(Tables(wordsA), reason);
    Expect(tableA2 != nullptr && tableA2->lineage == tableA1->lineage && fixture.mirror.Counts().inherited == 2u, "alternating table re-inherits from its own predecessor");
}

void testStableDeferredElementsSkipChangeRefills() {
    FakeDevice device;
    SlotTable table(device, 16u, 8u, 4u);
    Events::ChangeLog shared;
    Events::ChangeLog imageLog;
    Memo memo(shared, imageLog);
    std::map<std::uint32_t, std::shared_ptr<const void>> textures;
    std::uint64_t lookups = 0;
    Refill refill(table, memo,
                  [&](const SlotRequest& request) -> std::optional<ResolvedImage> {
                      ++lookups;
                      const Span span{0x300000000ull + request.words[0] * Events::RegionBytes, 0x1000u};
                      if (request.words[0] != 3u) return ResolvedImage{{}, span, true};
                      auto& owner = textures[request.words[0]];
                      if (owner == nullptr) owner = std::make_shared<int>(0);
                      return ResolvedImage{{0x1000u + request.words[0], 1u, owner}, span, false};
                  },
                  [](const SlotRequest&) -> std::optional<ResolvedSampler> { return std::nullopt; });
    Tables::TableMirror mirror(refill, shared, imageLog);
    mirror.SetDeferredStable(true);
    const auto tables = Tables({1u, 2u, 3u});
    std::string reason;
    std::vector<ImageUse> uses;
    const auto first = mirror.Build(tables, reason, &uses);
    Expect(first != nullptr && first->deferred.size() == 2u && uses.size() == 3u, "stable deferred mirror still reports all element uses");
    const auto afterInitial = lookups;
    static_cast<void>(shared.Note(0x300000000ull + 1u * Events::RegionBytes, 0x100u));
    static_cast<void>(imageLog.Note(0x300000000ull + 2u * Events::RegionBytes, 0x100u));
    uses.clear();
    const auto unchanged = mirror.Build(tables, reason, &uses);
    Expect(unchanged == first && lookups == afterInitial && mirror.Counts().unchanged == 1u && uses.size() == 3u, "writes to stable deferred elements skip refills and keep full uses");
    static_cast<void>(imageLog.Note(0x300000000ull + 3u * Events::RegionBytes, 0x100u));
    const auto nonDeferredRefill = mirror.Build(tables, reason);
    Expect(nonDeferredRefill == first && lookups == afterInitial + 1u && mirror.Counts().elements == 4u && mirror.Counts().kept == 2u, "writes to non-deferred elements still refill those elements alone");
    const auto updated = mirror.Build(Tables({1u, 4u, 3u}), reason);
    Expect(updated != nullptr && updated != first && lookups == afterInitial + 2u && updated->deferred.size() == 2u && updated->deferred[1].request.words[0] == 4u, "a changed deferred element in a new table is refilled");
    auto writtenStorage = Tables({5u, 6u});
    writtenStorage->elements[0].kind = static_cast<ShaderRecompiler::DescriptorBindingKind>(LastSampledKind + 1u);
    const auto storageMirror = mirror.Build(writtenStorage, reason);
    Expect(storageMirror != nullptr && storageMirror->deferred.size() == 2u, "written storage deferred elements mirror");
    const auto beforeStorageWrite = lookups;
    static_cast<void>(imageLog.Note(0x300000000ull + 5u * Events::RegionBytes, 0x100u));
    static_cast<void>(mirror.Build(writtenStorage, reason));
    Expect(lookups == beforeStorageWrite + 1u, "written deferred storage elements still watch changes");
}

void testElementIndexRecentRangesFastpath() {
    Events::ChangeLog shared;
    Events::ChangeLog imageLog;
    Tables::ElementIndex index;
    const std::vector<Heap::Span> spans{
        {0x400000000ull, 0x1000u},
        {0x400004000ull, 0x1000u},
        {0x400400000ull, 0x2000u},
    };
    index.Build(spans);
    const auto s0 = shared.Serial();
    const auto i0 = imageLog.Serial();
    static_cast<void>(shared.Note(0x400002000ull, 0x1000u));
    std::vector<std::uint32_t> hit;
    index.Changed(shared, s0, imageLog, i0, hit);
    Expect(hit.empty(), "recent-range fastpath skips non-overlapping writes in the same bucket");
    const auto s1 = shared.Serial();
    static_cast<void>(shared.Note(0x400004100ull, 0x100u));
    static_cast<void>(shared.Note(0x400004200ull, 0x100u));
    static_cast<void>(imageLog.Note(0x400400800ull, 0x200u));
    index.Changed(shared, s1, imageLog, i0, hit);
    Expect(hit == std::vector<std::uint32_t>({1u, 2u}), "recent-range fastpath finds and deduplicates overlapping elements");
    const auto s2 = shared.Serial();
    const auto i2 = imageLog.Serial();
    for (std::uint64_t k = 0; k < 40u; ++k) static_cast<void>(shared.Note(0x500000000ull + k * 0x10000ull, 0x100u));
    static_cast<void>(shared.Note(0x400000000ull, 0x100u));
    hit.clear();
    index.Changed(shared, s2, imageLog, i2, hit);
    Expect(hit == std::vector<std::uint32_t>({0u}), "ElementIndex stays exact across 40 recent writes");
    const auto s3 = shared.Serial();
    for (std::uint64_t k = 0; k < 140u; ++k) static_cast<void>(shared.Note(0x500000000ull + k * 0x10000ull, 0x100u));
    static_cast<void>(shared.Note(0x400000000ull, 0x100u));
    hit.clear();
    index.Changed(shared, s3, imageLog, i2, hit);
    Expect(hit == std::vector<std::uint32_t>({0u, 1u}), "ElementIndex falls back cleanly when delta exceeds recent window");
}

void testPreparedTablesBuildTheSameMirror() {
    Fixture plain;
    Fixture ahead;
    std::string reason;
    const std::vector<std::vector<std::uint32_t>> rounds{{1u, 2u, 3u}, {1u, 4u, 3u}, {1u, 4u}, {1u, 4u, 5u, 6u}, {1u, 4u, 5u, 6u}};
    for (const auto& words : rounds) {
        const auto first = Tables(words);
        const auto second = Tables(words);
        const auto prepared = Tables::PrepareTables(*second);
        const auto expected = plain.mirror.Build(first, reason);
        const auto mirror = ahead.mirror.Build(second, reason, nullptr, prepared.get());
        Expect(expected != nullptr && mirror != nullptr && mirror->map == expected->map && mirror->slotBase == expected->slotBase && mirror->id == expected->id && mirror->lineage == expected->lineage, "prepared tables build the same mirror");
        Expect(prepared != nullptr && prepared->taken, "a build takes the prepared tables");
    }
}

void testMapDeltaMatchesAFullCompare() {
    std::vector<std::uint32_t> words(1000u);
    for (std::size_t at = 0; at < words.size(); ++at) words[at] = static_cast<std::uint32_t>(at * 7u);
    auto held = words;
    for (const std::size_t at : {0u, 63u, 64u, 65u, 500u, 899u, 900u, 999u}) held[at] ^= 1u;
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> overrides{{910u, 5u}, {920u, held[920]}, {500u, held[500]}, {40u, 1u}, {40u, 2u}, {2000u, 3u}};
    auto wanted = words;
    for (const auto& [position, slot] : overrides) {
        if (position < wanted.size()) wanted[position] = slot;
    }
    std::size_t expected = 0;
    for (std::size_t at = 0; at < words.size(); ++at) expected += wanted[at] != held[at] ? 1u : 0u;
    std::size_t reported = 0;
    std::size_t last = 0;
    bool ordered = true;
    Tables::MapTail scratch;
    auto result = held;
    Tables::MapDelta(words, overrides, 900u, held, scratch, [&](std::size_t position, std::span<const std::uint32_t> changed) {
        if (position < last) ordered = false;
        last = position + changed.size();
        reported += changed.size();
        std::ranges::copy(changed, result.begin() + static_cast<std::ptrdiff_t>(position));
    });
    Expect(result == wanted && reported == expected && ordered, "a map delta reports exactly the changed words in order");
}

Tables::UploadBlock FakeBlock(std::size_t bytes) {
    auto memory = std::make_shared<std::vector<std::byte>>(bytes);
    const std::span<std::byte> view(*memory);
    return {std::move(memory), view};
}

std::vector<std::uint32_t> WordsOf(const Tables::UploadBlock& block, std::size_t count) {
    std::vector<std::uint32_t> words(count);
    std::memcpy(words.data(), block.bytes.data(), count * sizeof(std::uint32_t));
    return words;
}

void testUploadsKeepTheirBudgetAndAreTakenOnce() {
    Tables::Uploads uploads(8192u, 8192u);
    const std::vector<std::uint32_t> words(600u, 5u);
    Expect(uploads.Prepare(words, 10u, 1u, 9u) == nullptr, "nothing is written ahead before a device attaches");
    std::size_t made = 0;
    uploads.Attach([&](std::size_t bytes) {
        ++made;
        return FakeBlock(bytes);
    });
    auto first = uploads.Prepare(words, 10u, 1u, 9u);
    auto second = uploads.Prepare(words, 10u, 1u, 9u);
    Expect(first != nullptr && second != nullptr && first->Words() == 610u, "maps are written ahead while the budget lasts");
    Expect(uploads.Prepare(words, 10u, 1u, 9u) == nullptr && uploads.Counts().refused == 1u, "a map over the budget is left to the record thread");
    if (first == nullptr || second == nullptr) return;
    auto block = uploads.Take(*first);
    auto expected = words;
    expected[1] = 9u;
    Expect(block && block.bytes.size() == Tables::Uploads::BlockBytes(610u) && WordsOf(block, 600u) == expected, "a block holds the map with its patched word");
    Expect(!uploads.Take(*first), "a block is taken once");
    first.reset();
    second.reset();
    Expect(uploads.Counts().dropped == 1u && uploads.Counts().preparedBytes == 0u && uploads.Counts().spareBytes == 4096u, "a map nobody took goes back to the spares");
    Expect(uploads.Recycle(std::move(block)) && uploads.Counts().spareBytes == 8192u, "a finished map is used again");
    Expect(!uploads.Recycle(FakeBlock(4096u)), "spares over the budget are released");
    const auto third = uploads.Prepare(words, 10u, 1u, 9u);
    Expect(third != nullptr && made == 2u, "a new map takes a spare block first");
    uploads.Detach();
    Expect(third != nullptr && !uploads.Take(*third) && !uploads.Spare(4096u) && uploads.Prepare(words, 10u, 1u, 9u) == nullptr, "a detached device leaves no blocks behind");
}

void testUploadsSurviveADetachWhileWriting() {
    Tables::Uploads uploads;
    std::atomic<std::uint32_t> live{0};
    std::atomic<bool> attached{true};
    std::atomic<std::uint32_t> late{0};
    const auto attach = [&] {
        uploads.Attach([&](std::size_t bytes) {
            if (!attached.load()) late.fetch_add(1u);
            live.fetch_add(1u);
            auto* memory = new std::vector<std::byte>(bytes);
            const std::span<std::byte> view(*memory);
            return Tables::UploadBlock{std::shared_ptr<void>(memory, [&live](void* held) {
                                           delete static_cast<std::vector<std::byte>*>(held);
                                           live.fetch_sub(1u);
                                       }),
                                       view};
        });
    };
    attach();
    std::atomic<bool> stop{false};
    std::atomic<std::uint32_t> wrong{0};
    std::vector<std::thread> threads;
    for (std::uint32_t worker = 0; worker < 4u; ++worker) {
        threads.emplace_back([&, worker] {
            const std::vector<std::uint32_t> words(3000u, worker + 1u);
            while (!stop.load()) {
                const auto upload = uploads.Prepare(words, 4u, 0u, 77u);
                if (upload == nullptr) continue;
                auto block = uploads.Take(*upload);
                if (!block) continue;
                auto expected = words;
                expected[0] = 77u;
                if (WordsOf(block, words.size()) != expected) wrong.fetch_add(1u);
                static_cast<void>(uploads.Recycle(std::move(block)));
            }
        });
    }
    for (std::uint32_t round = 0; round < 50u; ++round) {
        std::this_thread::yield();
        uploads.Detach();
        attached.store(false);
        std::this_thread::yield();
        attached.store(true);
        attach();
    }
    stop.store(true);
    for (auto& thread : threads) thread.join();
    uploads.Detach();
    Expect(wrong.load() == 0u, "concurrent maps keep their own words");
    Expect(late.load() == 0u, "no block is made for a detached device");
    Expect(live.load() == 0u, "a detach releases every block");
}

std::shared_ptr<ShaderRecompiler::ResolvedImageTables> LargeTables(std::vector<std::uint32_t> words) {
    auto tables = Tables(std::move(words));
    tables->map.resize(Tables::PreparedUploadWords + 100u, 7u);
    return tables;
}

void testWrittenMapsMatchTheirMirror() {
    auto base = std::make_shared<Tables::Mirror>();
    base->slotBase = 40u;
    for (std::uint32_t word = 0; word < 60u; ++word) base->map.push_back(1000u + word);
    std::vector<std::uint32_t> scratch;
    for (std::uint32_t round = 0; round < 8u; ++round) {
        Tables::Mirror bound;
        bound.source = base;
        bound.slotBase = base->slotBase;
        auto expected = base->map;
        if ((round & 1u) != 0u) {
            for (std::uint32_t slot = 0; slot < 20u; ++slot) bound.tail.push_back(slot + 7u);
            std::ranges::copy(bound.tail, expected.begin() + 40);
        }
        if ((round & 2u) != 0u) bound.overrides.insert(bound.overrides.end(), {{3u, 9u}, {900u, 1u}});
        if ((round & 4u) != 0u) bound.overrides.insert(bound.overrides.end(), {{45u, 8u}, {59u, 6u}, {45u, 5u}});
        for (const auto& [position, slot] : bound.overrides) {
            if (position < expected.size()) expected[position] = slot;
        }
        auto whole = FakeBlock(256u);
        Tables::WriteMap(bound, whole.bytes, false, scratch);
        auto ahead = FakeBlock(256u);
        std::memcpy(ahead.bytes.data(), base->map.data(), 40u * sizeof(std::uint32_t));
        Tables::WriteMap(bound, ahead.bytes, true, scratch);
        Expect(WordsOf(whole, 60u) == expected, "a written map holds the mirror's words, slots and changes");
        Expect(WordsOf(ahead, 60u) == expected, "a map written ahead only needs its slots and changes");
    }
    auto plain = FakeBlock(256u);
    Tables::WriteMap(*base, plain.bytes, false, scratch);
    Expect(WordsOf(plain, 60u) == base->map, "a mirror without changes is written as it is");
}

void testMirrorsCarryTheMapWrittenAhead() {
    Tables::Uploads::Get().Attach(FakeBlock);
    Fixture fixture;
    std::string reason;
    Expect(Tables::PrepareTables(*Tables({1u, 2u, 3u}))->upload == nullptr, "a small map is left to the record thread");
    const auto tables = LargeTables({1u, 2u, 3u});
    const auto prepared = Tables::PrepareTables(*tables);
    Expect(prepared != nullptr && prepared->upload != nullptr, "preparing a table writes its map ahead");
    const auto mirror = fixture.mirror.Build(tables, reason, nullptr, prepared.get());
    Expect(mirror != nullptr && mirror->upload != nullptr && prepared->upload == nullptr, "the mirror takes over the map");
    if (mirror != nullptr && mirror->upload != nullptr) {
        auto block = Tables::Uploads::Get().Take(*mirror->upload);
        const std::vector<std::uint32_t> head(mirror->map.begin(), mirror->map.begin() + mirror->slotBase);
        Expect(mirror->upload->Words() == mirror->map.size() && block && WordsOf(block, mirror->slotBase) == head, "the map written ahead matches the mirror up to its slots");
    }
    const auto again = LargeTables({1u, 2u, 3u});
    const auto unused = Tables::PrepareTables(*again);
    const auto kept = fixture.mirror.Build(again, reason, nullptr, unused.get());
    Expect(kept == mirror && unused != nullptr && unused->upload == nullptr, "a kept mirror gives the unused map back");
    Expect(Tables::Uploads::Get().Counts().preparedBytes == 0u, "no map stays written ahead without an owner");
    Tables::Uploads::Get().Detach();
}

void testPreparedTablesAreTakenOnce() {
    Fixture first;
    Fixture second;
    std::string reason;
    const auto tables = Tables({1u, 2u});
    const auto prepared = Tables::PrepareTables(*tables);
    const auto one = first.mirror.Build(tables, reason, nullptr, prepared.get());
    const auto two = second.mirror.Build(tables, reason, nullptr, prepared.get());
    Expect(one != nullptr && two != nullptr && one->map == two->map, "a second build of taken tables computes its own");
}

}

int main() {
    testPreparedTablesBuildTheSameMirror();
    testPreparedTablesAreTakenOnce();
    testUploadsKeepTheirBudgetAndAreTakenOnce();
    testUploadsSurviveADetachWhileWriting();
    testWrittenMapsMatchTheirMirror();
    testMirrorsCarryTheMapWrittenAhead();
    testMapDeltaMatchesAFullCompare();
    testElementIndexRecentRangesFastpath();
    testElementIndexAtAddressAndChanged();
    testElementIndexUpdateFollowsMovedElements();
    testReleasedTablesAreDropped();
    testBoundedSpansMergeSmallestGaps();
    testQuietRegionsSkipSpanQueries();
    testChangedSpanRefillsInPlace();
    testInheritedTablesTakeOverTheirPredecessor();
    testNearbyWriteIsScannedOnce();
    testMirrorAppendsSlots();
    testMirrorReusedForSameTables();
    testWritesToElementImagesRefill();
    testNewTablesInheritTheirPredecessor();
    testSpansCoalesce();
    testUsesAreCoalescedSpans();
    testOutsideCutsHoles();
    testMirrorRefusesStorage();
    testMirrorAppendsSamplerSlots();
    testInheritedTablesMatchShiftedAndAlternating();
    testStableDeferredElementsSkipChangeRefills();
    if (failures != 0) return 1;
    std::printf("unified table mirror tests passed\n");
    return 0;
}
