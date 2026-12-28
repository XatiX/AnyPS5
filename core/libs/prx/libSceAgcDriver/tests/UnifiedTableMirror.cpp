#include "prx/libSceAgcDriver/Unified/include/TableChanges.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include "ImageTableAbi.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <map>
#include <memory>
#include <random>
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

std::vector<std::uint32_t> ElementsAt(const Tables::ElementIndex& index, std::uint64_t address) {
    std::vector<std::uint32_t> found;
    index.AtAddress(address, found);
    std::ranges::sort(found);
    return found;
}

std::vector<std::uint32_t> ElementsIn(const Tables::ElementIndex& index, std::uint64_t begin, std::uint64_t end) {
    std::vector<std::uint32_t> found;
    index.In(begin, end, [&](std::uint32_t element) { found.push_back(element); });
    std::ranges::sort(found);
    return found;
}

using Elements = std::vector<std::uint32_t>;

void testElementIndexFindsElements() {
    Tables::ElementIndex index;
    Expect(ElementsAt(index, 0x100000000ull).empty() && ElementsIn(index, 0u, ~std::uint64_t{0}).empty(), "an index that was never built finds nothing");
    index.Build(std::vector<Heap::Span>{{0x100000000ull, 0x2000u}, {0x200000000ull, 0x4000u}, {0x100000000ull, 0x1000u}, {0u, 0u}});
    Expect(ElementsAt(index, 0x100000000ull) == Elements{0u, 2u}, "every element at an address is found");
    Expect(ElementsAt(index, 0x200000000ull) == Elements{1u}, "an element behind the first span is found");
    Expect(ElementsAt(index, 0x100001000ull).empty(), "an address inside an element is not its address");
    Expect(ElementsIn(index, 0x100001000ull, 0x100001001ull) == Elements{0u}, "a range finds the elements it overlaps and no others");
    Expect(ElementsIn(index, 0x100002000ull, 0x200000000ull).empty(), "a range between two elements finds none");
    Expect(ElementsIn(index, 0u, ~std::uint64_t{0}) == Elements{0u, 1u, 2u}, "the whole memory finds every element with memory");
}

void testElementIndexCopiesStayApart() {
    std::vector<std::shared_ptr<const void>> retired;
    std::vector<Heap::Span> memory;
    for (std::uint64_t element = 0; element < 200u; ++element) memory.push_back({0x100000000ull + element * 0x10000u, 0x1000u});
    Tables::ElementIndex index;
    index.Build(memory);
    Tables::ElementIndex moved;
    moved.Follow(index, retired);
    Tables::ElementIndex kept;
    kept.Follow(index, retired);
    moved.Move(5u, {0x180000000ull, 0x2000u});
    Expect(ElementsAt(moved, 0x100050000ull).empty() && ElementsAt(moved, 0x180000000ull) == Elements{5u}, "a moved element is found at its new place before the index settles");
    moved.Settle();
    Expect(ElementsAt(moved, 0x100050000ull).empty() && ElementsAt(moved, 0x180000000ull) == Elements{5u}, "a moved element is found at its new place after the index settles");
    Expect(ElementsAt(kept, 0x100050000ull) == Elements{5u} && ElementsAt(kept, 0x180000000ull).empty(), "moving an element of one version leaves the other in place");
    index.Build(std::vector<Heap::Span>{{0x300000000ull, 0x1000u}});
    Expect(ElementsAt(kept, 0x100070000ull) == Elements{7u}, "building one version again leaves the others in place");
    moved.Move(5u, memory[5]);
    Expect(ElementsAt(moved, 0x100050000ull).size() >= 1u, "an element that moves back is found again");
    moved.Settle();
    Expect(ElementsAt(moved, 0x100050000ull) == Elements{5u} && ElementsAt(moved, 0x180000000ull).empty(), "an element that moved back is found once");
}

void testElementIndexMatchesAFullSearch() {
    struct Version {
        Tables::ElementIndex index;
        std::vector<Heap::Span> plain;
    };
    std::mt19937 random(27u);
    std::array<Version, 3> versions;
    std::vector<std::shared_ptr<const void>> retired;
    const auto fresh = [&]() -> Heap::Span {
        if (random() % 16u == 0u) return {};
        const auto bytes = random() % 64u == 0u ? 0x4000000u : 0x800u + (random() % 40u) * 0x1000u;
        return {0x100000000ull + (random() % 0x40000u) * 0x1000ull, bytes};
    };
    bool good = true;
    for (int step = 0; step < 4000 && good; ++step) {
        auto& version = versions[random() % versions.size()];
        const auto count = version.plain.size();
        switch (random() % 12u) {
        case 0u: {
            const auto& from = versions[random() % versions.size()];
            if (&from == &version) break;
            version.index.Follow(from.index, retired);
            version.plain = from.plain;
            break;
        }
        case 1u: {
            const auto next = 1500u + random() % 1500u;
            version.index.Resize(next);
            version.plain.resize(next);
            break;
        }
        case 2u:
            if (random() % 8u != 0u) break;
            for (auto& span : version.plain) span = fresh();
            version.index.Build(version.plain);
            break;
        default: {
            const auto moves = random() % 40u == 0u ? 1800u : random() % 20u;
            for (std::uint32_t move = 0; move < moves && count != 0u; ++move) {
                const auto position = random() % count;
                version.plain[position] = fresh();
                version.index.Move(position, version.plain[position]);
            }
            if (random() % 4u != 0u) version.index.Settle();
            break;
        }
        }
        good = version.index.Size() == version.plain.size();
        for (int probe = 0; probe < 4 && good; ++probe) {
            const auto begin = 0x100000000ull + (random() % 0x40000u) * 0x1000ull;
            const auto end = begin + 1u + random() % 0x100000u;
            Elements wanted;
            for (std::uint32_t element = 0; element < version.plain.size(); ++element) {
                const auto& span = version.plain[element];
                if (span.bytes != 0u && span.address < end && begin < span.address + span.bytes) wanted.push_back(element);
            }
            auto found = ElementsIn(version.index, begin, end);
            found.erase(std::unique(found.begin(), found.end()), found.end());
            good = found == wanted;
            if (version.plain.empty()) continue;
            const auto address = version.plain[random() % version.plain.size()].address;
            wanted.clear();
            for (std::uint32_t element = 0; element < version.plain.size(); ++element) {
                if (address != 0u && version.plain[element].address == address) wanted.push_back(element);
            }
            auto at = ElementsAt(version.index, address);
            at.erase(std::unique(at.begin(), at.end()), at.end());
            good = good && at == wanted;
        }
    }
    Expect(good, "an index with moved, resized and followed elements finds what a full search finds");
}

void testElementIndexReportsChanges() {
    Events::ChangeLog log;
    Tables::ElementIndex index;
    index.Build(std::vector<Heap::Span>{{0x100000000ull, 0x1000u}, {0x100100000ull, 0x1000u}, {}});
    const auto stamp = log.Serial();
    Elements found;
    index.Changed(log, stamp, found);
    Expect(found.empty(), "a quiet log changes no element");
    static_cast<void>(log.Note(0x100100800ull, 0x10u));
    index.Changed(log, stamp, found);
    Expect(found == Elements{1u}, "a note over an element is reported by the full check");
}

void testChangeFeedReportsEveryNoteOverATable() {
    std::mt19937 random(41u);
    Events::ChangeLog log;
    static_cast<void>(log.Note(0x100000000ull, 0x100u));
    Tables::ChangeFeed feed(log);
    Expect(!feed.Knows(0u), "notes from before the feed are not known");
    struct Note {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t position = 0;
    };
    struct Place {
        Heap::Span memory;
        std::uint64_t watchedAt = 0;
    };
    std::vector<Note> notes;
    std::vector<Place> places;
    std::vector<std::uint64_t> stamps{feed.Pull()};
    std::size_t asked = 0;
    const auto addressOf = [&] { return 0x100000000ull + (random() % 0x8000u) * 0x8000ull; };
    bool complete = true;
    bool exact = true;
    for (int round = 0; round < 400; ++round) {
        if (round % 7 == 0) {
            places.push_back({{addressOf(), 0x1000u + random() % 0x80000u}, stamps.back()});
            feed.Watch(places.back().memory.address, places.back().memory.bytes);
        }
        for (auto count = random() % 60u; count != 0u; --count) {
            const auto begin = addressOf() + random() % 0x1000u;
            const auto bytes = random() % 50u == 0u ? 0x2000000u : 1u + random() % 0x20000u;
            notes.push_back({begin, begin + bytes, log.NotesTaken()});
            static_cast<void>(log.Note(begin, bytes));
        }
        stamps.push_back(feed.Pull());
        const auto since = stamps[random() % 4u == 0u ? random() % stamps.size() : stamps.size() - 1u - random() % std::min<std::size_t>(stamps.size(), 6u)];
        if (!feed.Knows(since)) continue;
        for (const auto& place : places) {
            if (since < place.watchedAt) continue;
            ++asked;
            const auto touches = [&](std::uint64_t begin, std::uint64_t end) { return begin < place.memory.address + place.memory.bytes && place.memory.address < end; };
            std::uint64_t reported = 0;
            feed.Since(since, [&](std::uint64_t begin, std::uint64_t end, std::uint64_t position) {
                exact = exact && position >= since;
                if (touches(begin, end)) reported = std::max(reported, position + 1u);
            });
            std::uint64_t wanted = 0;
            for (const auto& note : notes) {
                if (note.position >= since && touches(note.begin, note.end)) wanted = std::max(wanted, note.position + 1u);
            }
            complete = complete && reported >= wanted;
        }
    }
    Expect(complete && asked > 1000u, "every note made after a place was watched is reported with its latest position");
    Expect(exact, "no note from before the asked position is reported");
    Expect(feed.Counts().kept < feed.Counts().notes, "notes beside all watched places are dropped");
}

void testChangeFeedForgetsHonestly() {
    Events::ChangeLog log;
    Tables::ChangeFeed feed(log);
    feed.Watch(0x100000000ull, std::uint64_t{Tables::ChangeFeed::Capacity + 100u} * Tables::ChangeFeed::BlockBytes);
    const auto start = feed.Pull();
    for (std::uint64_t block = 0; block < Tables::ChangeFeed::Capacity; ++block) static_cast<void>(log.Note(0x100000000ull + block * Tables::ChangeFeed::BlockBytes, 0x10u));
    const auto full = feed.Pull();
    Expect(feed.Knows(start) && feed.Ranges() == Tables::ChangeFeed::Capacity, "the feed keeps as many places as it has room for");
    static_cast<void>(log.Note(0x100000000ull, 0x10u));
    static_cast<void>(feed.Pull());
    Expect(feed.Knows(start) && feed.Ranges() == Tables::ChangeFeed::Capacity, "a place noted again takes no new room");
    static_cast<void>(log.Note(0x100000000ull + std::uint64_t{Tables::ChangeFeed::Capacity} * Tables::ChangeFeed::BlockBytes, 0x10u));
    static_cast<void>(feed.Pull());
    Expect(!feed.Knows(start) && feed.Knows(full), "a dropped place makes everything before it unknown");
    for (std::uint64_t note = 0; note < Events::ChangeLog::NotesKept; ++note) static_cast<void>(log.Note(0x900000000ull, 0x10u));
    const auto late = feed.Pull();
    Expect(!feed.Knows(full) && feed.Knows(late) && feed.Counts().lost != 0u, "a feed that fell far behind starts over");
}

void testChangeFeedSkipsNotesBeforeFirstWatch() {
    Events::ChangeLog log;
    Tables::ChangeFeed feed(log);
    for (std::uint64_t note = 0; note < Events::ChangeLog::NotesKept + 100u; ++note) static_cast<void>(log.Note(0x900000000ull, 0x10u));
    const auto before = feed.Pull();
    Expect(feed.Counts().lost == 0u && feed.Counts().notes == 0u && feed.Knows(before), "pulling before any watch advances cleanly without reporting lost notes");

    Events::ChangeLog log2;
    Tables::ChangeFeed feed2(log2);
    for (std::uint64_t note = 0; note < Events::ChangeLog::NotesKept + 100u; ++note) static_cast<void>(log2.Note(0x900000000ull, 0x10u));
    const auto watchedAt = log2.NotesTaken();
    feed2.Watch(0x200000000ull, 0x10000u);
    static_cast<void>(log2.Note(0x200000000ull, 0x10u));
    const auto after = feed2.Pull();
    Expect(feed2.Counts().lost == 0u && feed2.Counts().kept == 1u && feed2.Knows(watchedAt) && after == watchedAt + 1u, "first watch starts at the current log tail without false lost notes");
    bool sawWatched = false;
    feed2.Since(watchedAt, [&](std::uint64_t begin, std::uint64_t end, std::uint64_t) {
        if (begin <= 0x200000000ull && end > 0x200000000ull) sawWatched = true;
    });
    Expect(sawWatched, "notes recorded after the first watch are reported");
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
            auto tail = std::make_shared<std::vector<std::uint32_t>>();
            for (std::uint32_t slot = 0; slot < 20u; ++slot) tail->push_back(slot + 7u);
            std::ranges::copy(*tail, expected.begin() + 40);
            bound.tail = std::move(tail);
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

void testMapDifferenceComparesTheWords() {
    auto base = std::make_shared<Tables::Mirror>();
    base->map.assign(60u, 4u);
    base->slotBase = 40u;
    Tables::Mirror first;
    first.source = base;
    first.slotBase = 40u;
    first.tail = std::make_shared<const std::vector<std::uint32_t>>(20u, 6u);
    Tables::Mirror second = first;
    second.id = 9u;
    Expect(Tables::MapDifference(first, second).empty(), "two versions with the same words do not differ");
    second.overrides.emplace_back(45u, 7u);
    Expect(Tables::MapDifference(first, second) == "with 1 of 60 words changed, the first at 45 from 6 to 7", "a changed slot is named");
    Expect(!Tables::MapDifference(*base, first).empty(), "a version with its own slots differs from its base");
}

void testMirrorsListWhatChangedSinceTheOneBefore() {
    FakeDevice device;
    SlotTable table(device, 512u, 8u, 4u);
    Events::ChangeLog shared;
    Events::ChangeLog imageLog;
    Memo memo(shared, imageLog);
    std::set<std::uint32_t> ready;
    auto owner = std::make_shared<int>(0);
    Refill refill(table, memo,
                  [&](const SlotRequest& request) -> std::optional<ResolvedImage> {
                      const Span span{0x300000000ull + request.words[0] * Events::RegionBytes, 0x1000u};
                      if (!ready.contains(request.words[0])) return ResolvedImage{{}, span, true};
                      return ResolvedImage{{0x1000u + request.words[0], 1u, owner}, span, false};
                  },
                  [](const SlotRequest&) -> std::optional<ResolvedSampler> { return std::nullopt; });
    Tables::TableMirror mirror(refill, shared, imageLog);
    std::map<std::uint64_t, std::shared_ptr<const Tables::Mirror>> seen;
    std::uint32_t random = 12345u;
    const auto next = [&](std::uint32_t limit) {
        random = random * 1664525u + 1013904223u;
        return (random >> 8u) % limit;
    };
    std::vector<std::vector<std::uint32_t>> versions(3u);
    for (std::uint32_t version = 0; version < versions.size(); ++version) {
        for (std::uint32_t index = 0; index < 100u; ++index) versions[version].push_back(1u + index + (index < version * 10u ? 200u : 0u));
    }
    std::size_t listed = 0;
    std::size_t listedChanges = 0;
    std::size_t keptTails = 0;
    std::string reason;
    std::shared_ptr<ShaderRecompiler::ResolvedImageTables> held;
    std::vector<std::uint32_t> heldWords;
    for (unsigned round = 0; round < 600u; ++round) {
        auto& words = versions[next(3u)];
        for (std::uint32_t change = next(4u); change != 0u; --change) words[next(static_cast<std::uint32_t>(words.size()))] = 1u + next(500u);
        if (next(16u) == 0u) words.push_back(1u + next(500u));
        if (next(16u) == 0u && words.size() > 80u) words.pop_back();
        if (next(6u) == 0u) words.insert(words.begin() + next(static_cast<std::uint32_t>(words.size())), 1u + next(500u));
        if (next(6u) == 0u && words.size() > 80u) words.erase(words.begin() + next(static_cast<std::uint32_t>(words.size())));
        if (next(8u) == 0u) {
            const auto toggled = words[next(static_cast<std::uint32_t>(words.size()))];
            if (!ready.insert(toggled).second) ready.erase(toggled);
            static_cast<void>(imageLog.Note(0x300000000ull + toggled * Events::RegionBytes, 0x100u));
        }
        if (held == nullptr || next(3u) != 0u) {
            held = Tables(words);
            heldWords = words;
        }
        const auto built = mirror.Build(held, reason);
        Expect(built != nullptr, "a changing table keeps mirroring");
        if (built == nullptr) return;
        seen[built->id] = built;
        std::set<std::uint32_t> elements;
        bool own = true;
        for (const auto& element : built->deferred) own = own && element.index < heldWords.size() && element.request.words[0] == heldWords[element.index] && elements.insert(element.index).second;
        const auto waiting = static_cast<std::size_t>(std::ranges::count_if(heldWords, [&](std::uint32_t word) { return !ready.contains(word); }));
        Expect(own && elements.size() == waiting, "every deferred element of a table has one position");
        if (!built->samePositions) continue;
        const auto before = seen.find(built->previous);
        Expect(before != seen.end(), "a mirror names a version that was handed out");
        if (before == seen.end()) return;
        const auto& old = before->second->deferred;
        if (built->keepsTail) {
            auto expected = std::vector<std::uint32_t>(before->second->map.begin() + before->second->slotBase, before->second->map.end());
            auto now = std::vector<std::uint32_t>(built->map.begin() + built->slotBase, built->map.end());
            bool sameIndices = old.size() == built->deferred.size() && expected.size() == now.size();
            for (std::size_t position = 0; sameIndices && position < old.size(); ++position) {
                sameIndices = old[position].index == built->deferred[position].index;
                expected[old[position].index] = 0u;
                now[old[position].index] = 0u;
            }
            Expect(sameIndices && expected == now, "a mirror that keeps its tail differs from the one before only in the slots of its deferred elements");
            ++keptTails;
        }
        std::vector<std::uint32_t> changed;
        for (std::size_t position = 0; position < std::min(old.size(), built->deferred.size()); ++position) {
            const auto& left = old[position];
            const auto& right = built->deferred[position];
            if (left.request.kind != right.request.kind || left.request.flags != right.request.flags || left.request.words != right.request.words) changed.push_back(static_cast<std::uint32_t>(position));
        }
        Expect(changed == built->changed, "the positions a mirror lists are the ones a full compare finds");
        ++listed;
        listedChanges += changed.size();
    }
    Expect(listed > 100u && listedChanges > 100u && listedChanges < listed * 40u, "most versions list their changes and keep the rest in place");
    Expect(keptTails > 20u, "versions that only change elements in place keep their tail");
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


void testListedChangesBuildTheSameMirror() {
    FakeDevice device;
    SlotTable table(device, 2048u, 8u, 4u);
    Events::ChangeLog shared;
    Events::ChangeLog imageLog;
    Memo memo(shared, imageLog);
    auto owner = std::make_shared<int>(0);
    const auto spanOf = [](std::uint32_t word) { return Span{0x300000000ull + word * Events::RegionBytes, 0x1000u}; };
    Refill refill(table, memo,
                  [&](const SlotRequest& request) -> std::optional<ResolvedImage> {
                      if (request.words[0] % 40u != 0u) return ResolvedImage{{}, spanOf(request.words[0]), true};
                      return ResolvedImage{{0x1000u + request.words[0], 1u, owner}, spanOf(request.words[0]), false};
                  },
                  [&](const SlotRequest& request) -> std::optional<ResolvedSampler> { return ResolvedSampler{0x9000u + request.words[0], owner}; });
    Tables::TableMirror listed(refill, shared, imageLog);
    Tables::TableMirror compared(refill, shared, imageLog);
    listed.SetDeferredStable(true);
    compared.SetDeferredStable(true);
    std::mt19937 random(271227u);
    const auto finish = [](ShaderRecompiler::ResolvedImageTables& tables) {
        tables.map[Abi::HeaderElementCount] = static_cast<std::uint32_t>(tables.elements.size());
        tables.map[Abi::HeaderSamplerCount] = static_cast<std::uint32_t>(tables.samplers.size());
    };
    std::vector<std::shared_ptr<const ShaderRecompiler::ResolvedImageTables>> held;
    {
        auto first = Tables({});
        for (std::uint32_t index = 0; index < 400u; ++index) first->elements.push_back(Element(1u + index));
        first->samplers.resize(3u);
        for (std::uint32_t index = 0; index < 3u; ++index) first->samplers[index].words[0] = 1u + index;
        finish(*first);
        held.push_back(first);
    }
    std::string reason;
    std::map<std::uint64_t, std::shared_ptr<const Tables::Mirror>> seen;
    bool same = true;
    bool covered = true;
    bool changesRight = true;
    for (unsigned round = 0; round < 1500u; ++round) {
        const auto parent = held[random() % held.size()];
        auto next = std::make_shared<ShaderRecompiler::ResolvedImageTables>(*parent);
        std::vector<std::uint32_t> changedElements;
        for (auto change = random() % 6u; change != 0u; --change) {
            const auto element = random() % next->elements.size();
            next->elements[element] = Element(1u + random() % 900u);
            changedElements.push_back(static_cast<std::uint32_t>(element));
        }
        if (random() % 8u == 0u && next->elements.size() < 500u) {
            changedElements.push_back(static_cast<std::uint32_t>(next->elements.size()));
            next->elements.push_back(Element(1u + random() % 900u));
        }
        finish(*next);
        std::ranges::sort(changedElements);
        changedElements.erase(std::unique(changedElements.begin(), changedElements.end()), changedElements.end());
        const auto prepared = Tables::PrepareTables(*next);
        prepared->parent = parent;
        prepared->parentElements = parent->elements.size();
        prepared->changedElements = changedElements;
        std::vector<ImageUse> uses;
        const auto built = listed.Build(next, reason, &uses, prepared.get());
        const auto other = compared.Build(next, reason);
        if (built == nullptr || other == nullptr) {
            Expect(false, "a patched table mirrors");
            return;
        }
        seen[built->id] = built;
        const auto elementsOf = [](const Tables::Mirror& mirror) {
            std::map<std::uint32_t, std::uint32_t> out;
            for (const auto& element : mirror.deferred) out[element.index] = element.request.words[0];
            return out;
        };
        const auto mine = elementsOf(*built);
        same = same && built->map == other->map && mine == elementsOf(*other) && mine.size() == built->deferred.size();
        for (const auto& element : next->elements) {
            const auto span = spanOf(element.words[0]);
            covered = covered && std::ranges::any_of(uses, [&](const ImageUse& use) { return use.memory.address <= span.address && span.address + span.bytes <= use.memory.address + use.memory.bytes; });
        }
        if (built->samePositions && seen.contains(built->previous)) {
            const auto& old = seen[built->previous]->deferred;
            std::vector<std::uint32_t> changed;
            for (std::uint32_t position = 0; position < std::min(old.size(), built->deferred.size()); ++position) {
                if (old[position].request.words != built->deferred[position].request.words) changed.push_back(position);
            }
            changesRight = changesRight && changed == built->changed;
        }
        held.push_back(next);
        if (held.size() > 6u) held.erase(held.begin() + static_cast<std::ptrdiff_t>(random() % (held.size() - 1u)));
    }
    Expect(same, "a mirror made from the listed changes equals one made by comparing");
    Expect(covered, "the uses of a mirror cover the images of its elements");
    Expect(changesRight, "a mirror made from listed changes names the positions that changed");
    Expect(listed.Counts().listed > 1000u && listed.Counts().indexed * 4u < listed.Counts().listed && compared.Counts().listed == 0u, "most patched tables follow their change list and keep their address list");
}

void testEveryChainHasItsLineage() {
    Fixture fixture(512u);
    std::string reason;
    const auto build = [&](std::shared_ptr<ShaderRecompiler::ResolvedImageTables> tables, std::uint64_t chain, const std::shared_ptr<const ShaderRecompiler::ResolvedImageTables>& parent, std::vector<std::uint32_t> changed) {
        const auto prepared = Tables::PrepareTables(*tables);
        prepared->chain = chain;
        prepared->parent = parent;
        prepared->parentElements = parent != nullptr ? parent->elements.size() : 0u;
        prepared->changedElements = std::move(changed);
        return fixture.mirror.Build(tables, reason, nullptr, prepared.get());
    };
    std::vector<std::uint32_t> words(100u);
    for (std::uint32_t index = 0; index < words.size(); ++index) words[index] = 1u + index;
    const auto first = Tables(words);
    const auto firstMirror = build(first, 1u, nullptr, {});
    const auto other = Tables(words);
    const auto otherMirror = build(other, 2u, nullptr, {});
    words[5] = 300u;
    const auto child = Tables(words);
    const auto childMirror = build(child, 1u, first, {5u});
    words[6] = 301u;
    const auto lost = Tables(words);
    const auto lostMirror = build(lost, 1u, nullptr, {});
    Expect(firstMirror != nullptr && otherMirror != nullptr && childMirror != nullptr && lostMirror != nullptr, "tables of two chains mirror");
    if (firstMirror == nullptr || otherMirror == nullptr || childMirror == nullptr || lostMirror == nullptr) return;
    Expect(otherMirror->lineage != firstMirror->lineage && otherMirror->previous == firstMirror->id && otherMirror->map == firstMirror->map, "another chain opens its lineage from the mirror it was made from");
    Expect(childMirror->lineage == firstMirror->lineage && childMirror->previous == firstMirror->id, "a patched table stays in the lineage of its parent");
    Expect(lostMirror->previous != childMirror->id || lostMirror->lineage == childMirror->lineage, "a table of the same chain without a change list keeps the lineage");
}

void testSharedColumnsMatchPlainVectors() {
    using Pointer = std::shared_ptr<int>;
    struct Pair {
        Tables::SharedColumn<Pointer> column;
        std::vector<Pointer> plain;
    };
    std::mt19937 random(20261227u);
    std::array<Pair, 3> pairs;
    std::vector<std::shared_ptr<const void>> retired;
    bool same = true;
    for (int step = 0; step < 6000; ++step) {
        auto& pair = pairs[random() % pairs.size()];
        const auto count = pair.plain.size();
        const auto position = count == 0u ? 0u : random() % count;
        switch (random() % 8u) {
        case 0u: {
            const auto next = random() % 300u;
            pair.column.Resize(next);
            pair.plain.resize(next);
            break;
        }
        case 1u: {
            const auto& from = pairs[random() % pairs.size()];
            if (&from == &pair) break;
            pair.column.Follow(from.column, retired);
            pair.plain = from.plain;
            break;
        }
        case 2u:
            if (count != 0u) same = same && pair.column.Take(position) == std::exchange(pair.plain[position], nullptr);
            break;
        case 3u:
            if (count == 0u) break;
            pair.column.Clear(position);
            pair.plain[position] = nullptr;
            break;
        case 4u:
            if (count == 0u || pair.column.Extract(position) != pair.plain[position]) {
                same = same && count == 0u;
                break;
            }
            pair.column.Clear(position);
            pair.plain[position] = nullptr;
            break;
        default:
            if (count != 0u) pair.column.At(position) = pair.plain[position] = std::make_shared<int>(step);
            break;
        }
        for (const auto& checked : pairs) {
            same = same && checked.column.size() == checked.plain.size();
            for (std::size_t at = 0; same && at < checked.plain.size(); ++at) same = checked.column[at] == checked.plain[at];
        }
    }
    Expect(same, "shared columns hold what plain vectors hold while copies share their chunks");
    pairs = {};
    retired.clear();
    auto value = std::make_shared<int>(1);
    Tables::SharedColumn<Pointer> first;
    first.Resize(200u);
    first.At(150u) = value;
    auto second = first;
    Expect(value.use_count() == 2, "a copied column shares its chunks");
    second.At(151u) = value;
    Expect(first[151u] == nullptr && second[150u] == value, "a write to a copy leaves the first column alone");
}

void testOwnerRunsMatchTheirElements() {
    using Runs = Tables::OwnerRuns;
    constexpr auto none = ~std::uint32_t{0};
    std::mt19937 random(12272026u);
    std::vector<std::shared_ptr<const void>> elements;
    const auto fresh = [] { return std::shared_ptr<const void>(std::make_shared<int>(0)); };
    Runs runs;
    std::vector<std::shared_ptr<const void>> retired;
    std::vector<std::uint32_t> scratch;
    std::size_t built = 0;
    const auto fill = [&] {
        built = 0;
        runs.Fill(elements.size(), retired, [&](std::size_t begin, std::size_t end) {
            built += end - begin;
            return std::make_shared<const Runs::Block>(elements.begin() + static_cast<std::ptrdiff_t>(begin), elements.begin() + static_cast<std::ptrdiff_t>(end));
        });
        retired.clear();
    };
    const auto matches = [&] {
        std::size_t position = 0;
        for (const auto& run : runs.Runs()) {
            if (run.begin != position || run.end <= run.begin || run.block == nullptr || run.block->size() != run.end - run.begin || run.end - run.begin > 2u * Runs::RunSize) return false;
            for (const auto& owner : *run.block) {
                if (position >= elements.size() || owner != elements[position++]) return false;
            }
        }
        return position == elements.size();
    };
    bool good = true;
    for (int step = 0; step < 4000; ++step) {
        switch (random() % 4u) {
        case 0u: {
            std::vector<std::shared_ptr<const void>> next;
            std::vector<std::uint32_t> previous;
            for (std::size_t at = 0; at < elements.size(); ++at) {
                if (random() % 90u == 0u) continue;
                if (random() % 90u == 0u) {
                    next.push_back(fresh());
                    previous.push_back(none);
                }
                next.push_back(elements[at]);
                previous.push_back(static_cast<std::uint32_t>(at));
                if (random() % 400u == 0u) at = random() % elements.size();
                if (next.size() > 700u) break;
            }
            Runs moved;
            moved.Move(runs, previous, scratch);
            runs = std::move(moved);
            elements = std::move(next);
            break;
        }
        case 1u: {
            const auto count = random() % 600u;
            for (std::size_t at = count; at < elements.size(); ++at) static_cast<void>(runs.Take(at));
            const auto before = elements.size();
            elements.resize(count);
            for (std::size_t at = before; at < count; ++at) elements[at] = fresh();
            break;
        }
        default:
            for (int change = 0; change < 3 && !elements.empty(); ++change) {
                const auto at = random() % elements.size();
                static_cast<void>(runs.Take(at));
                elements[at] = fresh();
            }
            break;
        }
        fill();
        good = good && matches();
    }
    Expect(good, "owner runs hold the owners of their elements after moves, changes and resizes");
    elements.assign(2000u, nullptr);
    for (auto& element : elements) element = fresh();
    runs = {};
    fill();
    Expect(built == 2000u && matches(), "owner runs cover a new table");
    fill();
    Expect(built == 0u, "a table without a change builds no owner run");
    elements.insert(elements.begin() + 1000, fresh());
    std::vector<std::uint32_t> previous(elements.size());
    for (std::size_t at = 0; at < previous.size(); ++at) previous[at] = at == 1000u ? none : static_cast<std::uint32_t>(at < 1000u ? at : at - 1u);
    Runs moved;
    moved.Move(runs, previous, scratch);
    runs = std::move(moved);
    fill();
    Expect(built <= 2u * Runs::RunSize && matches(), "an inserted element only builds the owner run around it");
}

}

int main() {
    testListedChangesBuildTheSameMirror();
    testEveryChainHasItsLineage();
    testSharedColumnsMatchPlainVectors();
    testOwnerRunsMatchTheirElements();
    testPreparedTablesBuildTheSameMirror();
    testPreparedTablesAreTakenOnce();
    testUploadsKeepTheirBudgetAndAreTakenOnce();
    testUploadsSurviveADetachWhileWriting();
    testWrittenMapsMatchTheirMirror();
    testMapDifferenceComparesTheWords();
    testMirrorsCarryTheMapWrittenAhead();
    testMirrorsListWhatChangedSinceTheOneBefore();
    testMapDeltaMatchesAFullCompare();
    testElementIndexFindsElements();
    testElementIndexCopiesStayApart();
    testElementIndexMatchesAFullSearch();
    testElementIndexReportsChanges();
    testChangeFeedReportsEveryNoteOverATable();
    testChangeFeedForgetsHonestly();
    testChangeFeedSkipsNotesBeforeFirstWatch();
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
