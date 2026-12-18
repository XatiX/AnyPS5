#include "prx/libSceAgcDriver/Unified/include/FrozenIndices.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include <cstdio>
#include <sys/mman.h>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void expect(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

using Range = FrozenIndices::Range;
using Fetch = FrozenIndices::Fetch;

void testBounds() {
    auto pages = std::make_unique<PageTable>();
    constexpr std::uint64_t base = 0x10000;
    static_cast<void>(pages->Register(base, PageBytes));
    expect(FrozenIndices::CpuPages(*pages, base, 4), "tracked CPU input");
    expect(!FrozenIndices::CpuPages(*pages, base + PageBytes - 2, 4), "untracked tail");
    static_cast<void>(pages->MarkGpuOwned(base, PageBytes));
    expect(!FrozenIndices::CpuPages(*pages, base, 4), "GPU owner");
    std::array<std::uint32_t, 2> indices{7, 5};
    const auto address = reinterpret_cast<std::uintptr_t>(indices.data());
    std::array fetches{Fetch{base + 2, base + 40, 8, 4, 0}, Fetch{base, base + 24, 4, 4, 0}};
    const std::array unions{Range{base, base + 40}};
    std::vector<std::byte> scratch;
    FrozenIndices frozen;
    const auto prepare = [&](std::int32_t first) { return frozen.Prepare(scratch, address, 2, 4, first, fetches, unions); };
    if (prepare(-4)) {
        const auto* w = frozen.For(0);
        expect(w && w->begin == base + 4 && w->end == base + 30, "merged widths and signed base");
    } else {
        expect(false, "valid 32-bit indices");
    }
    expect(!prepare(-6) && !frozen.For(0), "negative vertex invalidates the prior snapshot");
    indices[0] = UINT32_MAX - 1;
    expect(!prepare(2), "effective index overflow");
    indices[0] = UINT32_MAX;
    expect(!prepare(-4), "restart marker");
    indices[0] = 7;
    fetches[0].end = base + 29;
    expect(!prepare(-4), "one byte short in one merged attribute");
    fetches[0].stride = 0;
    expect(!prepare(-4), "zero stride");
    expect(!frozen.Prepare(scratch, address, 2, 1, 0, fetches, unions), "unsupported index size");
    expect(!frozen.Prepare(scratch, address, 32769, 2, 0, fetches, unions), "over 64 KiB");
    fetches[0] = {base, base + 40, 4, 4, 0};
    expect(!frozen.Prepare(scratch, 0, 2, 4, 0, fetches, unions) && !frozen.For(0), "failed read cannot reuse a snapshot");
}

void testBinding(std::uint32_t* vertices, std::size_t bytes) {
    const auto base = reinterpret_cast<std::uintptr_t>(vertices);
    auto& core = MemoryCore::Get();
    VertexPageHashes hashes;
    std::vector<std::byte> mirror(bytes);
    const auto consume = [&](Range range) {
        const std::array spans{range};
        const auto before = hashes.hashed + hashes.reused;
        core.BumpConsumeEpoch();
        for (const auto& dirty : core.ConsumeDirtyIn(spans, true, &hashes)) {
            if (dirty.address < base || dirty.address - base > bytes || dirty.size > bytes - (dirty.address - base)) {
                expect(false, "dirty range inside vertex buffer");
                continue;
            }
            std::memcpy(mirror.data() + (dirty.address - base), reinterpret_cast<const void*>(dirty.address), dirty.size);
        }
        return hashes.hashed + hashes.reused - before;
    };
    const auto full = consume({base, bytes});
    expect(full == bytes / PageBytes, "full reference checks each busy page");
    vertices[0] = 11;
    vertices[1] = 22;
    vertices[2] = 33;
    vertices[2048] = 44;
    vertices[4096] = 55;

    std::array<std::uint16_t, 3> live{0, 1, 2048};
    const auto address = reinterpret_cast<std::uintptr_t>(live.data());
    const std::array fetches{Fetch{base, base + bytes, 4, 4, 0}};
    const std::array unions{Range{base, base + bytes}};
    std::vector<std::byte> scratch;
    std::array<std::byte, 48> ring{};
    RingSpace space(ring.size(), 16);
    expect(space.Allocate(1, 1, 0) == 0, "reserve a non-index prefix");
    RecordPlans::CommandList list;
    std::array<std::uint64_t, 101> patch{};
    const auto handle = reinterpret_cast<std::uintptr_t>(ring.data());
    const auto fetch = [&](std::uint16_t index) {
        std::uint32_t value;
        std::memcpy(&value, mirror.data() + index * 4u, sizeof(value));
        return value;
    };
    const auto draw = [&](bool replay) {
        FrozenIndices frozen;
        const auto expected = live;
        if (!frozen.Prepare(scratch, address, 3, 2, 0, fetches, unions)) {
            expect(false, "capture direct draw");
            return;
        }
        live[2] = replay ? 4096 : 2;
        const auto checked = consume(frozen.For(0)->Select());
        std::printf("%s full=%llu checked=%llu\n", replay ? "replay" : "direct",
                    static_cast<unsigned long long>(full), static_cast<unsigned long long>(checked));
        expect(checked == (replay ? 1u : 3u) && checked < full, replay ? "fresh replay checks one page" : "direct checks three pages");
        const auto input = frozen.Upload(space, reinterpret_cast<VkBuffer>(handle), ring, 1, 0, [](Range) { expect(false, "unexpected ring failure"); });
        if (!input) {
            expect(false, "ring allocation");
            return;
        }
        std::uint64_t reportedFull = 0, reportedSelected = 0;
        frozen.CountPages(reportedFull, reportedSelected);
        expect(reportedFull == full && reportedSelected == checked, "page request counters agree with busy visits");
        patch.fill(UINT64_MAX);
        const auto operands = IndexOperands(patch, *input, 2);
        bool issued = false;
        RecordPlans::FunctionSink sink([&](const RecordPlans::Issued& command) {
            const auto v = command.values;
            if (command.op != RecordPlans::Op::Index || v.size() != 3 || v[0] != handle ||
                v[1] != (replay ? 32u : 16u) || v[2] != VK_INDEX_TYPE_UINT16) return false;
            auto bound = expected;
            std::memcpy(bound.data(), reinterpret_cast<const std::byte*>(v[0]) + v[1], sizeof(bound));
            expect(bound == expected && bound != live, "issued slice holds pre-rewrite bytes");
            for (const auto index : bound) {
                if (index >= bytes / 4) return false;
                expect(fetch(index) == vertices[index], "bound index fetch matches full reference");
            }
            issued = true;
            return true;
        });
        if (!replay) {
            expect(list.Add(RecordPlans::Op::Index, operands), "learn index operands");
            const std::array values{operands[0].value, operands[1].value, operands[2].value};
            expect(sink.Issue({RecordPlans::Op::Index, values, {}}), "direct index offset");
        } else {
            expect(RecordPlans::EmitList(list, {{}, patch, {}}, sink) == RecordPlans::EmitStop::None, "replay patches index offset");
        }
        expect(issued, "binding inspected");
    };
    draw(false);
    draw(true);
    std::uint16_t original = 0;
    std::memcpy(&original, ring.data() + 20, sizeof(original));
    expect(original == 2048, "replay preserves the first slice");
    expect(fetch(4096) == 0, "excluded dirty page remains pending");
    expect(consume({base + 4 * PageBytes, 4}) == 1 && fetch(4096) == 55, "later consume uploads the excluded page");

    space.RetainLast(2);
    live[2] = 2;
    FrozenIndices frozen;
    if (!frozen.Prepare(scratch, address, 3, 2, 0, fetches, unions)) {
        expect(false, "capture before ring exhaustion");
        return;
    }
    consume(frozen.For(0)->Select());
    live[2] = 4096;
    vertices[4096] = 66;
    bool restored = false;
    const auto refused = frozen.Upload(space, reinterpret_cast<VkBuffer>(handle), ring, 3, 1, [&](Range range) {
        restored = range == Range{base, bytes} && consume(range) == full;
    });
    expect(!refused && restored && fetch(live[2]) == 66, "full recheck before fallback to changed live indices");
    expect(space.Allocate(6, 3, 2) == 0, "reuse only after the issuing batch completes");
}

}

int main() {
    testBounds();
    constexpr auto bytes = 20 * PageBytes;
    auto* data = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (data == MAP_FAILED) return 1;
    const auto base = reinterpret_cast<std::uintptr_t>(data);
    auto& core = MemoryCore::Get();
    core.Pages().SetWindowed(true);
    core.Register(base, bytes);
    for (unsigned i = 0; i < PageTable::BusyAfterWrites; ++i) {
        core.AdvanceFrame();
        expect(core.PrepareHostWrite(base, bytes), "prepare busy pages");
        static_cast<void>(core.ConsumeDirty());
    }
    bool busy = true;
    for (auto page = base; page < base + bytes; page += PageBytes) busy &= core.Pages().HasBusyIn(page, PageBytes);
    expect(busy, "all vertex pages are busy");
    if (busy) testBinding(static_cast<std::uint32_t*>(data), bytes);
    core.Unregister(base, bytes);
    core.Pages().SetWindowed(false);
    ::munmap(data, bytes);
    return failures ? 1 : 0;
}
