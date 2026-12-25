#include "prx/libSceAgcDriver/Unified/include/Residency.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidentUploads.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuWritten.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include <algorithm>
#include <array>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/mman.h>
#endif
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <cstring>
#include <vector>
#include <map>
#include <set>
#include <utility>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

class FakeDevice final : public ResidencyDevice {
public:
    std::uint32_t poolLimit = 4;
    bool failBind = false;
    std::set<std::uint32_t> pools;
    std::map<std::uint64_t, std::uint64_t> buffers;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::pair<std::uint32_t, std::uint32_t>> bound;
    std::uint64_t nextHandle = 1;
    std::uint64_t bindCalls = 0;

    bool CreatePool(std::uint32_t pool) override {
        if (pools.size() >= poolLimit) return false;
        pools.insert(pool);
        return true;
    }
    void DestroyPool(std::uint32_t pool) override { pools.erase(pool); }
    std::optional<DeviceBuffer> CreateBuffer(std::uint64_t bytes) override {
        const auto handle = nextHandle++;
        buffers.emplace(handle, bytes);
        return DeviceBuffer{handle, handle << 40u};
    }
    void DestroyBuffer(std::uint64_t handle) override { buffers.erase(handle); }
    bool Bind(std::uint64_t handle, std::span<const ChunkBind> binds) override {
        ++bindCalls;
        if (failBind) return false;
        for (const auto& bind : binds) {
            if (bind.bound) bound[{handle, bind.offset}] = {bind.chunk.pool, bind.chunk.index};
            else bound.erase({handle, bind.offset});
        }
        return true;
    }
};

void testAddBindsNothing() {
    FakeDevice device;
    Residency residency(device, 0);
    Expect(residency.Add(0x10008000, 0x30000), "a range is added");
    Expect(!residency.Add(0x10010000, 0x1000), "an overlapping range is refused");
    Expect(device.buffers.size() == 1 && device.buffers.begin()->second == MirrorWindowBytes, "a range below 512 GiB lies in the one mirror buffer over the window");
    Expect(device.bound.empty() && device.pools.empty(), "adding a range binds no memory");
    Expect(residency.Owns(0x10008000, 0x30000) && !residency.Owns(0x10008000, 0x30001) && !residency.Owns(0x10000000, 1), "ownership follows the added bytes");
    Expect(!residency.Translate(0x10008000, 4).has_value(), "an unbound page has no device address");
}

void testMakeResidentBindsCoveringChunks() {
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(0x10008000, 0x30000);
    const auto made = residency.MakeResident(0x1000f000, 0x2000, 1);
    Expect(made.size() == 1 && made[0].address == 0x10008000 && made[0].size == 0x18000, "the first resident span starts at the range and ends at the second chunk");
    Expect(device.bound.size() == 2 && device.pools.size() == 1, "two chunks are bound from one pool");
    const auto again = residency.MakeResident(0x10010000, 0x100, 2);
    Expect(again.empty(), "a bound chunk is not bound again");
    const auto span = residency.Translate(0x10009000, 0x10);
    Expect(span && span->offset == 0x10009000 && span->address == (std::uint64_t{1} << 40u) + 0x10009000, "a resident page translates to the mirror base plus its guest address");
    Expect(!residency.Translate(0x1001f000, 0x2000).has_value(), "a span reaching an unbound chunk does not translate");
    const auto tail = residency.MakeResident(0x10030000, 0x10000, 3);
    Expect(tail.size() == 1 && tail[0].address == 0x10030000 && tail[0].size == 0x8000, "the last span ends at the range");
    Expect(residency.Counts().boundBytes == 3 * ChunkBytes, "bound bytes are counted");
}

void testEvictionTakesTheOldestRange() {
    FakeDevice device;
    Residency residency(device, 2 * ChunkBytes);
    residency.Add(0x20000000, 2 * ChunkBytes);
    residency.Add(0x30000000, 2 * ChunkBytes);
    residency.MakeResident(0x20000000, 2 * ChunkBytes, 1);
    residency.MakeResident(0x30000000, 2 * ChunkBytes, 2);
    const auto none = residency.Evict(2);
    Expect(none.size() == 1 && none[0].address == 0x20000000 && none[0].size == 2 * ChunkBytes, "the range used least recently is evicted");
    Expect(!residency.Translate(0x20000000, 4).has_value() && residency.Translate(0x30000000, 4).has_value(), "eviction unbinds only the evicted range");
    Expect(residency.Evict(3).empty(), "nothing is evicted within the budget");
    residency.MakeResident(0x20000000, ChunkBytes, 3);
    Expect(residency.Evict(3).size() == 1 && residency.Translate(0x20000000, 4).has_value(), "a range in use this frame is kept");
    Expect(residency.Counts().evicted == 2, "evictions are counted");
}

void testEvictionKeepsVetoedRanges() {
    FakeDevice device;
    Residency residency(device, ChunkBytes);
    residency.Add(0x20000000, ChunkBytes);
    residency.Add(0x30000000, ChunkBytes);
    residency.MakeResident(0x20000000, ChunkBytes, 1);
    residency.MakeResident(0x30000000, ChunkBytes, 2);
    residency.SetKeep([](std::uint64_t address, std::uint64_t) { return address == 0x20000000; });
    const auto evicted = residency.Evict(3);
    Expect(evicted.size() == 1 && evicted[0].address == 0x30000000, "a range the veto keeps is passed over for a newer one");
    Expect(residency.Translate(0x20000000, 4).has_value(), "the vetoed range stays bound");
    residency.SetKeep([](std::uint64_t, std::uint64_t) { return true; });
    residency.MakeResident(0x30000000, ChunkBytes, 3);
    Expect(residency.Evict(4).empty() && residency.Counts().boundBytes == 2 * ChunkBytes, "nothing is evicted when every range is vetoed");
}

void testRemoveReturnsChunks() {
    FakeDevice device;
    device.poolLimit = 1;
    Residency residency(device, 0);
    residency.Add(0x40000000, PoolBytes);
    Expect(residency.MakeResident(0x40000000, PoolBytes, 1).size() == 1, "a whole pool is bound");
    residency.Add(0x60000000, ChunkBytes);
    Expect(residency.MakeResident(0x60000000, ChunkBytes, 1).empty() && residency.Counts().refused == 1, "binding past the pools is refused");
    residency.Remove(0x40000000);
    Expect(device.bound.empty() && residency.Counts().boundBytes == 0, "removing a range unbinds it");
    Expect(residency.MakeResident(0x60000000, ChunkBytes, 2).size() == 1, "removed chunks are reused");
}

void testFailedBindKeepsChunksFree() {
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(0x50000000, ChunkBytes);
    device.failBind = true;
    Expect(residency.MakeResident(0x50000000, ChunkBytes, 1).empty(), "a failed bind makes nothing resident");
    device.failBind = false;
    Expect(residency.MakeResident(0x50000000, ChunkBytes, 1).size() == 1 && residency.Counts().boundBytes == ChunkBytes, "the chunks of a failed bind are bound later");
}

struct GuestBlock {
    std::vector<std::byte> storage = std::vector<std::byte>(9 * ChunkBytes);
    std::uint64_t base = Aligned();
    std::byte* At(std::uint64_t offset) { return reinterpret_cast<std::byte*>(base + offset); }
    std::uint64_t Mirror(std::uint64_t offset) const { return base + offset - MirrorSegmentBase(base + offset); }
    std::uint64_t Aligned() const {
        const auto first = (reinterpret_cast<std::uint64_t>(storage.data()) + ChunkBytes - 1) & ~(ChunkBytes - 1);
        return MirrorSegmentBase(first) == MirrorSegmentBase(first + 4 * ChunkBytes - 1) ? first : first + 4 * ChunkBytes;
    }
};

void testRejectedEvictionKeepsBytesAndSlot() {
    FakeDevice device;
    Residency residency(device, ChunkBytes);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    for (auto index : {0u, 1u, 2u}) residency.Add(guest.base + index * ChunkBytes, ChunkBytes);
    std::memset(guest.At(0), 0x57, ChunkBytes);
    Expect(uploads.Prepare(guest.base, ChunkBytes, 1), "old range is prepared");
    Expect(uploads.Prepare(guest.base + ChunkBytes, ChunkBytes, 2), "current range is prepared");
    std::memset(guest.At(0), 0xa3, ChunkBytes);
    const auto before = Residency::Unbinds();
    const auto calls = device.bindCalls;
    device.failBind = true;
    Expect(uploads.Evict(2).empty(), "a rejected unbind cannot evict the oldest range");
    Expect(device.bindCalls == calls + 1 && Residency::Unbinds() == before, "eviction stops on rejection without publishing an unbind");
    Expect(residency.Counts().boundBytes == 2 * ChunkBytes && residency.Counts().evicted == 0 && uploads.Counts().evictedRanges == 0,
           "rejected eviction preserves residency accounting");
    Expect(residency.Translate(guest.base, ChunkBytes).has_value(), "rejected eviction retains the old mapping");
    device.failBind = false;
    Expect(uploads.Prepare(guest.base + 2 * ChunkBytes, ChunkBytes, 2), "new range is prepared after rejection");
    std::set<std::pair<std::uint32_t, std::uint32_t>> slots;
    for (const auto& entry : device.bound) slots.insert(entry.second);
    Expect(slots.size() == 3, "the still bound slot cannot be assigned to another guest chunk");
    const auto taken = uploads.Take();
    Expect(taken.size() == 3 && taken.front().guest == guest.base && taken.front().bytes.size() == ChunkBytes &&
           taken.front().bytes.front() == std::byte{0x57} && taken.front().bytes.back() == std::byte{0x57},
           "rejected eviction keeps the original upload snapshot");
    const auto retried = uploads.Evict(2);
    Expect(retried.size() == 1 && retried.front().address == guest.base && device.bound.size() == 2, "next eviction retries the original victim once");
}

void testRejectedRemovePreservesSharedHolder() {
    FakeDevice device;
    Residency residency(device, 0);
    constexpr std::uint64_t base = 0x30000000;
    const auto edge = base + ChunkBytes + ChunkBytes / 2;
    residency.Add(base, edge - base);
    residency.Add(edge, ChunkBytes / 2);
    residency.MakeResident(base, edge - base, 1);
    residency.MakeResident(edge, ChunkBytes / 2, 1);
    const auto before = residency.Removals();
    device.failBind = true;
    residency.Remove(base);
    Expect(residency.Removals() == before && residency.Translate(base, 2 * ChunkBytes).has_value(), "failed remove retains both holders and the private chunk");
    device.failBind = false;
    residency.Remove(edge);
    Expect(device.bound.size() == 2 && residency.Translate(base, edge - base).has_value(), "the shared chunk is still owned after the other holder leaves");
    residency.Remove(base);
    Expect(device.bound.empty() && residency.Counts().boundBytes == 0, "successful removal retires both chunks");
}

void testReleaseKeepsPendingSlices() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base, 3 * ChunkBytes);
    *guest.At(0) = std::byte{0x12};
    *guest.At(2 * ChunkBytes) = std::byte{0x34};
    Expect(uploads.Prepare(guest.base, 3 * ChunkBytes, 1), "three contiguous chunks are prepared");
    const std::vector<GuestSpan> middle{{guest.base + ChunkBytes, ChunkBytes}};
    std::memset(guest.At(0), 0xee, 3 * ChunkBytes);
    device.failBind = true;
    Expect(uploads.Release(middle, {}).empty() && residency.Translate(guest.base, 3 * ChunkBytes).has_value(), "failed partial release preserves the whole upload");
    device.failBind = false;
    const auto released = uploads.Release(middle, {});
    Expect(released.size() == 1 && released.front().address == middle.front().address && released.front().size == ChunkBytes, "retry releases just the middle chunk");
    const auto taken = uploads.Take();
    Expect(taken.size() == 2 && taken[0].bytes.size() == ChunkBytes && taken[1].bytes.size() == ChunkBytes &&
           taken[0].guest == guest.base && taken[1].guest == guest.base + 2 * ChunkBytes && taken[0].offset == guest.Mirror(0) &&
           taken[1].offset == guest.Mirror(2 * ChunkBytes) && taken[0].bytes.front() == std::byte{0x12} && taken[1].bytes.front() == std::byte{0x34},
           "only still bound slices retain their original guest bytes and offsets");
}

template<class Core, class Uploads>
void trackStaging(Core& core, Uploads& uploads, bool enabled) {
    if constexpr (requires { core.SetStagedHashes(enabled); uploads.TrackBusy(core); }) {
        core.SetStagedHashes(enabled);
        if (enabled) uploads.TrackBusy(core);
    }
}

void testBusyUploadReceipts() {
    GuestBlock guest;
    const auto base = guest.base;
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    auto* core = &MemoryCore::Get();
    trackStaging(*core, uploads, true);
    Expect(residency.Add(base, ChunkBytes), "the test buffer is mapped");
    Expect(uploads.Prepare(base, PageBytes, 1), "the test page is resident");
    static_cast<void>(uploads.Take());
    core->Register(base, PageBytes);
    const std::array span{std::pair{base, PageBytes}};
    const auto consume = [&] {
        core->BumpConsumeEpoch();
        const auto dirty = core->ConsumeDirtyIn(span);
        return core->WithoutGpuWritten(dirty);
    };
    const auto send = [&](const std::vector<DirtyRange>& ranges) {
        uploads.NoteDirty(ranges);
        return uploads.Take();
    };
    const auto firstByte = [&](const std::vector<PendingUpload>& pending, std::byte value) {
        for (const auto& part : pending) {
            if (part.guest == base && !part.bytes.empty() && part.bytes.front() == value) return true;
        }
        return false;
    };
    for (unsigned frame = 1; frame <= 3; ++frame) {
        core->AdvanceFrame();
        core->PrepareHostWrite(base, 1);
        *guest.At(0) = static_cast<std::byte>(frame);
        Expect(firstByte(send(consume()), static_cast<std::byte>(frame)), "a new CPU byte reaches staging during setup");
    }
    if (!core->Pages().HasBusyIn(base, PageBytes)) {
        Expect(false, "the third write made the page busy");
        core->Unregister(base, PageBytes);
        trackStaging(*core, uploads, false);
        return;
    }
    Expect(consume().empty(), "an unchanged busy page needs no upload");

    const auto whole = [&](const std::vector<PendingUpload>& parts) {
        return parts.size() == 1 && parts.front().guest == base && parts.front().bytes.size() == PageBytes &&
            std::memcmp(parts.front().bytes.data(), guest.At(0), PageBytes) == 0;
    };
    for (unsigned i = 0; i < 100; ++i) {
        const auto a = static_cast<std::byte>(i + 4);
        *guest.At(PageBytes - 1) = a;
        const auto dirty = consume();
        *guest.At(PageBytes - 1) = std::byte{0xfe};
        uploads.NoteDirty(std::array{DirtyRange{base + PageBytes, 1}});
        uploads.NoteDirty(dirty);
        *guest.At(PageBytes - 1) = a;
        const auto restored = consume();
        const auto pending = uploads.Take();
        Expect(pending.size() == 2 && pending.back().guest == base && pending.back().bytes.size() == PageBytes &&
            pending.back().bytes.back() == std::byte{0xfe}, "unaligned pending slab contains B");
        Expect(whole(send(restored)), "pending B cannot suppress restored A");
        Expect(consume().empty(), "matching staged A keeps its observation");
    }
    *guest.At(0) = std::byte{0xa3};
    const auto failed = consume();
    uploads.SetView([](std::uint64_t, std::size_t) -> const std::byte* { throw std::runtime_error("rejected snapshot"); });
    bool rejected = false;
    try {
        uploads.NoteDirty(failed);
    } catch (const std::runtime_error& error) {
        rejected = std::string_view(error.what()) == "rejected snapshot";
    }
    uploads.SetView(nullptr);
    Expect(rejected && uploads.Take().empty(), "failed copy queued no bytes");
    Expect(whole(send(consume())), "failed copy must not suppress another attempt");
    Expect(consume().empty(), "retried full page is settled");
    const auto before = *guest.At(0);
    *guest.At(0) = std::byte{0xf1};
    const auto partial = send({DirtyRange{base, 1}});
    *guest.At(0) = before;
    Expect(firstByte(partial, std::byte{0xf1}) && whole(send(consume())), "partial staging invalidates full page equality");
    Expect(consume().empty(), "full page after a fragment is settled");
    const auto released = uploads.Release({GuestSpan{base, ChunkBytes}}, {});
    Expect(!released.empty() && !core->WithoutGpuWritten(core->ConsumeDirtyIn(span)).empty(), "release retires the busy digest");
    core->Unregister(base, PageBytes);
    trackStaging(*core, uploads, false);
}

struct UploadViews {
    GuestBlock original;
    GuestBlock replacement;
    bool moving = true;
    bool omitted = false;
    bool alternate = false;

    static UploadViews* current;

    static const std::byte* Resolve(std::uint64_t address, std::size_t bytes) {
        auto& state = *current;
        const auto offset = address - state.original.base;
        if (state.moving && offset < 2 * PageBytes && offset + bytes > PageBytes) {
            state.alternate = !state.alternate;
            if (state.alternate) return state.original.At(offset);
        }
        return state.replacement.At(offset);
    }

    static std::vector<std::pair<std::uint64_t, std::uint64_t>> Committed(std::uint64_t address, std::size_t bytes, bool) {
        if (current->omitted) return {};
        return {{address, address + bytes}};
    }
};

UploadViews* UploadViews::current = nullptr;

void testSupersededUpload(bool retry) {
    FakeDevice device;
    Residency residency(device, 0);
    GpuWritten written;
    ResidentUploads uploads(residency, UploadViews::Committed, &written);
    UploadViews views;
    UploadViews::current = &views;
    uploads.SetView(UploadViews::Resolve);
    const auto base = views.original.base;
    const auto missing = base + PageBytes;
    views.moving = false;
    std::memset(views.replacement.At(0), 0x41, ChunkBytes);
    residency.Add(base, ChunkBytes);
    uploads.Prepare(base, ChunkBytes, 1);
    views.moving = true;
    uploads.NoteDirty(std::vector<DirtyRange>{{missing, PageBytes}});
    views.moving = false;
    std::memset(views.replacement.At(PageBytes), 0x42, PageBytes);
    if (retry) {
        written.Note(missing + 256, 64, 7);
        uploads.Evict(2);
    }
    std::vector<FlatUpload> flat;
    UploadByteSlab bytes;
    uploads.TakeFlat(flat, bytes);
    std::vector<unsigned> visits(ChunkBytes);
    bool exact = true;
    for (const auto& upload : flat) {
        const auto offset = upload.guest - base;
        if (offset >= ChunkBytes || upload.dataSize > ChunkBytes - offset || upload.offset != views.original.Mirror(offset) ||
            upload.dataOffset > bytes.Size() || upload.dataSize > bytes.Size() - upload.dataOffset) {
            exact = false;
            continue;
        }
        for (std::size_t i = 0; i < upload.dataSize; ++i) {
            ++visits[offset + i];
            if (bytes.Data()[upload.dataOffset + i] != *views.replacement.At(offset + i)) exact = false;
        }
    }
    for (std::size_t i = 0; i < visits.size(); ++i) {
        const bool failed = i >= PageBytes && i < 2 * PageBytes;
        const bool gpu = i >= PageBytes + 256 && i < PageBytes + 320;
        if (visits[i] != unsigned(!failed || (retry && !gpu))) exact = false;
    }
    Expect(exact, retry ? "no queued copy overwrites a GPU slice or duplicates a recovered byte" : "the old upload omits a failed page before retry");
    UploadViews::current = nullptr;
}

void testChangingUploadView(bool full) {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency, UploadViews::Committed);
    UploadViews views;
    UploadViews::current = &views;
    uploads.SetView(UploadViews::Resolve);
    const auto base = views.original.base;
    const auto missing = base + PageBytes;
    const auto first = full ? base : base + 13;
    const auto end = full ? base + ChunkBytes : base + 3 * PageBytes - 17;
    std::memset(views.original.At(0), 0x31, ChunkBytes);
    std::memset(views.replacement.At(0), 0x42, ChunkBytes);
    residency.Add(base, ChunkBytes);
    if (full) {
        Expect(uploads.Prepare(base, ChunkBytes, 1), "initial binding succeeds");
    } else {
        Expect(uploads.PrepareFilled(base, ChunkBytes, 1), "dirty binding succeeds");
        uploads.NoteDirty(std::vector<DirtyRange>{{first, end - first}});
    }
    const auto sent = uploads.Take();
    Expect(sent.size() == 2 && sent[0].guest == first && sent[0].bytes == std::vector<std::byte>(missing - first, std::byte{0x42}) &&
               sent[1].guest == missing + PageBytes && sent[1].offset == views.original.Mirror(2 * PageBytes) &&
               sent[1].bytes == std::vector<std::byte>(end - missing - PageBytes, std::byte{0x42}),
           "a changing alias omits only the unstable page, including on first bind");
    Expect(!uploads.Pending(), "a failed read cannot spin within a frame");
    const auto due = [&] {
        return uploads.PendingOverlaps([&](auto begin, auto stop) { return begin == missing && stop == missing + PageBytes; });
    };
    views.omitted = true;
    uploads.Evict(2);
    Expect(uploads.Pending() && due(), "only the failed page becomes due");
    Expect(uploads.Take().empty() && !uploads.Pending(), "an absent page is neither uploaded nor polled again this frame");
    views.omitted = false;
    views.moving = false;
    std::memset(views.replacement.At(PageBytes), 0x59, PageBytes);
    uploads.Evict(3);
    Expect(due(), "a later commitment gap cannot erase an earlier failure");
    std::vector<FlatUpload> flat;
    UploadByteSlab bytes;
    uploads.TakeFlat(flat, bytes);
    Expect(flat.size() == 1 && flat[0].guest == missing && flat[0].offset == views.original.Mirror(PageBytes) && flat[0].dataSize == PageBytes &&
               std::memcmp(bytes.Data() + flat[0].dataOffset, views.replacement.At(PageBytes), PageBytes) == 0,
           "the replacement page reaches staging without another dirty note");
    uploads.Evict(4);
    Expect(!uploads.Pending() && uploads.Take().empty(), "recovered bytes are consumed once");
    UploadViews::current = nullptr;
}

#if defined(_WIN32) || defined(__linux__)
bool protectUploadPage(std::byte* page, bool close) {
#ifdef _WIN32
    DWORD previous = 0;
    return VirtualProtect(page, PageBytes, close ? PAGE_NOACCESS : PAGE_READWRITE, &previous) != 0;
#else
    return ::mprotect(page, PageBytes, close ? PROT_NONE : (PROT_READ | PROT_WRITE)) == 0;
#endif
}

void testUnavailableUpload(bool alias) {
    FakeDevice device;
    Residency residency(device, 0);
    GpuWritten written;
    ResidentUploads uploads(residency, UploadViews::Committed, &written);
    UploadViews views;
    UploadViews::current = &views;
    views.moving = false;
    if (alias) uploads.SetView(UploadViews::Resolve);
    const auto base = views.original.base;
    const auto missing = base + PageBytes;
    auto* source = (alias ? views.replacement : views.original).At(0);
    residency.Add(base, ChunkBytes);
    uploads.PrepareFilled(base, ChunkBytes, 1);
    std::memset(source, 0x35, 3 * PageBytes);
    const bool closed = protectUploadPage(source + PageBytes, true);
    Expect(closed, "test page became inaccessible");
    if (!closed) return;
    uploads.NoteDirty(std::vector<DirtyRange>{{base + 7, 3 * PageBytes - 11}});
    const auto sent = uploads.Take();
    const bool restored = protectUploadPage(source + PageBytes, false);
    Expect(restored, "test page became accessible");
    if (!restored) return;
    Expect(sent.size() == 2 && sent[0].guest == base + 7 && sent[0].bytes == std::vector<std::byte>(PageBytes - 7, std::byte{0x35}) &&
               sent[1].guest == missing + PageBytes && sent[1].bytes == std::vector<std::byte>(PageBytes - 4, std::byte{0x35}),
           "an inaccessible source is excluded from direct and alias copies");
    std::memset(source + PageBytes, 0x54, PageBytes);
    written.Note(missing + 256, 64, 7);
    uploads.Evict(2);
    uploads.NoteDirty(std::vector<DirtyRange>{{missing, 32}});
    const auto retry = uploads.Take();
    Expect(retry.size() == 3 && retry[0].guest == missing && retry[0].bytes == std::vector<std::byte>(32, std::byte{0x54}) &&
               retry[1].guest == missing + 32 && retry[1].bytes == std::vector<std::byte>(224, std::byte{0x54}) &&
               retry[2].guest == missing + 320 && retry[2].bytes == std::vector<std::byte>(PageBytes - 320, std::byte{0x54}),
           "fresh CPU bytes are not retried and a GPU overwrite splits the retry");
    written.Discard(missing + 256, 64);
    uploads.Evict(3);
    Expect(!uploads.Pending(), "retired GPU bytes do not return as CPU retries");
    UploadViews::current = nullptr;
}
#endif

void testPartialUploadRelease() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base, 3 * ChunkBytes);
    std::memset(guest.At(2 * ChunkBytes), 0x69, ChunkBytes);
    uploads.Prepare(guest.base, 3 * ChunkBytes, 1);
    const auto released = uploads.Release({{guest.base + ChunkBytes, ChunkBytes}}, {});
    const auto sent = uploads.Take();
    Expect(released.size() == 1 && sent.size() == 2 && sent[0].guest == guest.base && sent[0].bytes.size() == ChunkBytes &&
               sent[1].guest == guest.base + 2 * ChunkBytes && sent[1].offset == guest.Mirror(2 * ChunkBytes) &&
               sent[1].bytes == std::vector<std::byte>(ChunkBytes, std::byte{0x69}),
           "a released middle chunk splits a queued copy and preserves both surviving offsets");
}

void testUploadsFollowResidency() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    for (std::uint64_t at = 0; at < 3 * ChunkBytes; ++at) *guest.At(at) = static_cast<std::byte>(at * 7);
    residency.Add(guest.base, 3 * ChunkBytes);
    const std::vector<DirtyRange> early{{guest.base, 0x1000}};
    uploads.NoteDirty(early);
    Expect(uploads.Take().empty() && uploads.Counts().skippedBytes == 0x1000, "a dirty page that is not resident is not uploaded");
    Expect(uploads.Prepare(guest.base + 0x1000, 0x100, 1), "preparing a span makes it resident");
    auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].offset == guest.Mirror(0) && taken[0].bytes.size() == ChunkBytes && std::memcmp(taken[0].bytes.data(), guest.At(0), ChunkBytes) == 0, "a newly resident chunk is uploaded in full");
    std::memset(guest.At(0x2000), 0x5a, 0x1000);
    const std::vector<DirtyRange> dirty{{guest.base + 0x2000, 0x1000}, {guest.base + ChunkBytes, 0x1000}};
    uploads.NoteDirty(dirty);
    taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].offset == guest.Mirror(0x2000) && taken[0].bytes.size() == 0x1000 && taken[0].bytes[0] == std::byte{0x5a}, "a dirty resident page is uploaded alone");
    Expect(uploads.Prepare(guest.base, 3 * ChunkBytes, 2), "the rest of the range is made resident");
    taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].offset == guest.Mirror(ChunkBytes) && taken[0].bytes.size() == 2 * ChunkBytes, "only the newly bound chunks are uploaded, as one span");
    Expect(!uploads.Prepare(guest.base + 2 * ChunkBytes, 2 * ChunkBytes, 2), "a span past the range is refused");
}

void testDirtyRangesAcrossRangeEdgesUploadTheirResidentPart() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base + 0x2000, 0x2000);
    Expect(uploads.Prepare(guest.base + 0x2000, 0x2000, 1), "a range inside one chunk is made resident");
    static_cast<void>(uploads.Take());
    std::memset(guest.At(0x1000), 0x11, 0x4000);
    const std::vector<DirtyRange> dirty{{guest.base + 0x1000, 0x4000}};
    uploads.NoteDirty(dirty);
    const auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].guest == guest.base + 0x2000 && taken[0].offset == guest.Mirror(0x2000) && taken[0].bytes.size() == 0x2000 && taken[0].bytes[0] == std::byte{0x11}, "a dirty range wider than the served range uploads the served part");
    Expect(uploads.Counts().skippedBytes == 0x2000, "only the pages outside the served range are skipped");
}

void testEvictionDropsPendingUploads() {
    FakeDevice device;
    Residency residency(device, ChunkBytes);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base, ChunkBytes);
    residency.Add(guest.base + 2 * ChunkBytes, ChunkBytes);
    uploads.Prepare(guest.base, ChunkBytes, 1);
    uploads.Take();
    const std::vector<DirtyRange> dirty{{guest.base, 0x1000}};
    uploads.NoteDirty(dirty);
    uploads.Prepare(guest.base + 2 * ChunkBytes, ChunkBytes, 2);
    const auto evicted = uploads.Evict(2);
    Expect(evicted.size() == 1 && evicted[0].address == guest.base, "the older range is evicted");
    const auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].guest == guest.base + 2 * ChunkBytes, "uploads into an evicted range are dropped");
    Expect(uploads.Counts().evictedRanges == 1, "evicted ranges are counted");
}

void testServedRangeReplacesUnboundRanges() {
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(0x70010000, 0x1000);
    residency.Add(0x70030000, 0x2000);
    residency.Add(0x6fff0000, 0x20000);
    Expect(residency.RemoveUnboundInside(0x70000000, 0x100000) == 2, "unbound ranges inside are removed");
    Expect(residency.Owns(0x6fff0000, 0x20000), "a range reaching outside is kept");
    residency.Remove(0x6fff0000);
    Expect(residency.Add(0x70000000, 0x100000), "the whole range is added once the ranges inside are gone");
    residency.MakeResident(0x70000000, ChunkBytes, 1);
    residency.Add(0x80000000, ChunkBytes);
    residency.MakeResident(0x80000000, ChunkBytes, 1);
    Expect(residency.RemoveUnboundInside(0x70000000, 0x20000000) == 0, "bound ranges are kept");
    const auto base = residency.Base(0x70008000);
    Expect(base && base->offset == 0x70008000 && base->bytes == 0xf8000 && base->address == (std::uint64_t{1} << 40u) + 0x70008000, "the base of an address does not need its chunk bound");
    Expect(residency.Base(0x70020000).has_value() && !residency.Translate(0x70020000, 4).has_value(), "an unbound page has a base but no translation");
    residency.SetBudget(ChunkBytes);
    residency.Touch(0x70000000, 5);
    const auto evicted = residency.Evict(5);
    Expect(evicted.size() == 1 && evicted[0].address == 0x80000000, "a touched range is kept over an older one");
}

void testRemovedRangesKeepTheMirror() {
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(0x70010000, 0x1000);
    residency.Add(0x90000000, ChunkBytes);
    residency.MakeResident(0x90000000, ChunkBytes, 1);
    const auto before = residency.Translate(0x90000000, 4);
    Expect(residency.RemoveUnboundInside(0x70000000, 0x100000) == 1, "an unbound range inside is removed");
    residency.Remove(0x90000000);
    Expect(device.buffers.size() == 1 && device.bound.empty() && residency.Removals() == 2 && residency.Counts().segments == 1, "removed ranges unbind their memory and keep the mirror buffer");
    Expect(!residency.Translate(0x90000000, 4).has_value() && residency.MirrorAddress(0x90000000) == (std::uint64_t{1} << 40u) + 0x90000000, "a removed range has no translation, its mirror address stays");
    residency.Add(0x90000000, ChunkBytes);
    residency.MakeResident(0x90000000, ChunkBytes, 2);
    const auto after = residency.Translate(0x90000000, 4);
    Expect(before && after && before->address == after->address && before->handle == after->handle, "a range added again at an address has the device address it had");
    Expect(residency.Add(std::uint64_t{3} << MirrorSegmentBits, ChunkBytes) && device.buffers.size() == 1, "a range elsewhere below 512 GiB uses the same window buffer");
    Expect(residency.Add(MirrorWindowBytes + (std::uint64_t{3} << MirrorSegmentBits), ChunkBytes) && device.buffers.size() == 2, "a range above the window gets the buffer of its 64 GiB segment");
    Expect(!residency.Add(MirrorWindowBytes - ChunkBytes, 2 * ChunkBytes) && residency.Counts().refused == 1, "a range across the end of the window is refused");
}

void testSpansAcrossAdjacentRangesTranslate() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base, ChunkBytes + 0x8000);
    residency.Add(guest.base + ChunkBytes + 0x8000, 0x8000);
    residency.Add(guest.base + 3 * ChunkBytes, ChunkBytes);
    Expect(uploads.Prepare(guest.base, ChunkBytes + 0x8000, 1), "the first range is made resident");
    static_cast<void>(uploads.Take());
    Expect(!residency.Translate(guest.base + ChunkBytes, ChunkBytes).has_value(), "a span reaching a range that is not resident does not translate");
    std::memset(guest.At(ChunkBytes + 0x8000), 0x77, 0x8000);
    Expect(uploads.Prepare(guest.base + ChunkBytes + 0x8000, 0x8000, 1), "the second range joins the chunk the first one bound");
    const auto taken = uploads.Take();
    Expect(device.bound.size() == 2 && residency.Counts().sharedChunks == 1 && residency.Counts().boundBytes == 2 * ChunkBytes, "a chunk two ranges share is bound once");
    Expect(taken.size() == 1 && taken[0].guest == guest.base + ChunkBytes + 0x8000 && taken[0].offset == guest.Mirror(ChunkBytes + 0x8000) && taken[0].bytes.size() == 0x8000 && taken[0].bytes[0] == std::byte{0x77}, "the joining range uploads its own part of the shared chunk");
    const auto span = residency.Translate(guest.base + 0x4000, 2 * ChunkBytes - 0x4000);
    Expect(span && span->offset == guest.Mirror(0x4000) && span->bytes == 2 * ChunkBytes - 0x4000, "a span over two adjacent resident ranges is one device range");
    uploads.Prepare(guest.base + 3 * ChunkBytes, ChunkBytes, 1);
    Expect(!residency.Translate(guest.base + ChunkBytes, 3 * ChunkBytes).has_value(), "a span over a gap between ranges does not translate");
    residency.Remove(guest.base);
    Expect(device.bound.size() == 2 && residency.Translate(guest.base + ChunkBytes + 0x8000, 0x8000).has_value(), "removing one holder keeps the shared chunk bound for the other");
    residency.Remove(guest.base + ChunkBytes + 0x8000);
    Expect(device.bound.size() == 1, "the shared chunk is unbound with its last holder");
}

void testCoverFillsTheGapsBetweenRanges() {
    FakeDevice device;
    Residency residency(device, 0);
    residency.Add(0x60010000, 0x8000);
    residency.Add(0x60030000, 0x10000);
    residency.MakeResident(0x60010000, 0x8000, 1);
    Expect(!residency.Add(0x60014000, 0x30000), "a span that partly overlaps a bound range is not added as one range");
    Expect(residency.Covering(0x60014000, 0x30000).empty(), "a span with gaps between ranges is not covered");
    Expect(residency.Cover(0x60014000, 0x30000), "the gaps of a span become ranges");
    const auto pieces = residency.Covering(0x60014000, 0x30000);
    Expect(pieces.size() == 4 && pieces[0].address == 0x60014000 && pieces[0].size == 0x4000 && pieces[1].address == 0x60018000 && pieces[1].size == 0x18000 && pieces[2].address == 0x60030000 && pieces[2].size == 0x10000 && pieces[3].address == 0x60040000 && pieces[3].size == 0x4000, "a covered span lists its part of each range in order");
    Expect(residency.Counts().ranges == 4 && residency.Counts().gapRanges == 2, "two gap ranges join the two ranges that were there");
    Expect(residency.Owns(0x60010000, 0x8000) && residency.Owns(0x60030000, 0x10000) && residency.Translate(0x60010000, 0x8000).has_value(), "the ranges that were there keep their bytes and their memory");
    Expect(residency.Cover(0x60014000, 0x30000) && residency.Counts().gapRanges == 2, "covering a covered span adds nothing");
    Expect(!residency.Cover(MirrorWindowBytes - ChunkBytes, 2 * ChunkBytes), "a span across the end of the window is not covered");
}

void testSpansOverSeveralRangesAreMadeResidentTogether() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    for (std::uint64_t at = 0; at < 4 * ChunkBytes; ++at) *guest.At(at) = static_cast<std::byte>(at * 13 + (at >> 16u));
    residency.Add(guest.base, ChunkBytes + 0x4000);
    Expect(uploads.Prepare(guest.base, ChunkBytes + 0x4000, 1), "the first range is made resident");
    static_cast<void>(uploads.Take());
    Expect(!uploads.Prepare(guest.base + 0x8000, 3 * ChunkBytes, 1), "a span reaching past its range is refused until it is covered");
    Expect(residency.Cover(guest.base + 0x8000, 3 * ChunkBytes), "the rest of the span becomes a range");
    Expect(uploads.Prepare(guest.base + 0x8000, 3 * ChunkBytes, 2), "a span over two ranges is made resident");
    const auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].guest == guest.base + ChunkBytes + 0x4000 && taken[0].bytes.size() == 2 * ChunkBytes + 0x4000 && std::memcmp(taken[0].bytes.data(), guest.At(ChunkBytes + 0x4000), 2 * ChunkBytes + 0x4000) == 0, "only the bytes of the new range are uploaded");
    const auto span = residency.Translate(guest.base + 0x8000, 3 * ChunkBytes);
    Expect(span && span->offset == guest.Mirror(0x8000) && span->bytes == 3 * ChunkBytes, "the span is one device range");
    Expect(device.bound.size() == 4 && residency.Counts().sharedChunks == 1, "the chunk both ranges share is bound once");
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> committedHalf(std::uint64_t address, std::size_t bytes, bool) {
    return {{address, address + bytes / 2}};
}

void testFullUploadsReadCommittedPagesOnly() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency, committedHalf);
    GuestBlock guest;
    std::memset(guest.At(0), 0x33, ChunkBytes);
    residency.Add(guest.base, ChunkBytes);
    uploads.Prepare(guest.base, ChunkBytes, 1);
    const auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].bytes[0] == std::byte{0x33} && taken[0].bytes[ChunkBytes / 2] == std::byte{0}, "uncommitted pages of a full upload read as zeros");
}

void testDirtyUploadsSkipUnreadablePages() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency, committedHalf);
    GuestBlock guest;
    residency.Add(guest.base, ChunkBytes);
    uploads.Prepare(guest.base, ChunkBytes, 1);
    static_cast<void>(uploads.Take());
    std::memset(guest.At(0), 0x44, ChunkBytes / 2);
    const std::vector<DirtyRange> dirty{{guest.base, ChunkBytes}};
    uploads.NoteDirty(dirty);
    const auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].guest == guest.base && taken[0].offset == guest.Mirror(0) && taken[0].bytes.size() == ChunkBytes / 2 && taken[0].bytes[0] == std::byte{0x44}, "a dirty range uploads only its readable pages");
    Expect(uploads.Counts().skippedBytes == ChunkBytes / 2, "the unreadable pages of a dirty range are skipped, not zeroed");
}

}

void testHeldPrefixStopsAtTheFirstUnboundChunk() {
    FakeDevice device;
    Residency residency(device, 0);
    const std::uint64_t base = 0x40000000ull;
    Expect(residency.Add(base, 8 * ChunkBytes) && residency.Add(base + 8 * ChunkBytes, 4 * ChunkBytes), "two adjacent ranges are added");
    Expect(residency.HeldPrefix(base, ChunkBytes) == 0u, "nothing is held before a range is made resident");
    static_cast<void>(residency.MakeResident(base, 3 * ChunkBytes, 1));
    Expect(residency.HeldPrefix(base + 0x100, 8 * ChunkBytes) == 3 * ChunkBytes - 0x100, "the prefix ends at the first chunk that is not held");
    Expect(residency.HeldPrefix(base + 0x100, 0x800) == 0x800 && residency.HeldPrefix(base + 3 * ChunkBytes, 0x10) == 0u, "a span inside held chunks is whole and one outside is empty");
    static_cast<void>(residency.MakeResident(base + 3 * ChunkBytes, 5 * ChunkBytes, 1));
    static_cast<void>(residency.MakeResident(base + 8 * ChunkBytes, 2 * ChunkBytes, 1));
    Expect(residency.HeldPrefix(base, 12 * ChunkBytes) == 10 * ChunkBytes, "the prefix runs on into the adjacent range");
    Expect(residency.HeldPrefix(base + 9 * ChunkBytes, 4 * ChunkBytes) == ChunkBytes && residency.HeldPrefix(base + 12 * ChunkBytes, ChunkBytes) == 0u && residency.HeldPrefix(base, 0) == 0u, "the prefix stops at an unbound chunk, past the ranges and for an empty span");
}

void testReleasedChunksAreUploadedAgainWhenNeeded() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    for (std::uint64_t at = 0; at < 4 * ChunkBytes; ++at) *guest.At(at) = static_cast<std::byte>(at * 5);
    residency.Add(guest.base, 4 * ChunkBytes);
    Expect(uploads.Prepare(guest.base, 4 * ChunkBytes, 1), "the range is made resident");
    uploads.Take();
    const auto unbindsBefore = Residency::Unbinds();
    const std::vector<DirtyRange> dirty{{guest.base + ChunkBytes, 0x1000}, {guest.base + 3 * ChunkBytes, 0x1000}};
    uploads.NoteDirty(dirty);
    const std::vector<GuestSpan> spans{{guest.base + 0x8000, 2 * ChunkBytes + 0x8000}};
    const auto released = uploads.Release(spans, {});
    Expect(released.size() == 1 && released[0].address == guest.base + ChunkBytes && released[0].size == 2 * ChunkBytes, "only the chunks wholly inside the span are released");
    Expect(residency.Counts().boundBytes == 2 * ChunkBytes && device.bound.size() == 2, "the released chunks are unbound");
    Expect(Residency::Unbinds() == unbindsBefore + 1, "a release is counted as one unbind");
    Expect(residency.Translate(guest.base, 0x100).has_value() && !residency.Translate(guest.base + ChunkBytes, 0x100).has_value() && residency.Translate(guest.base + 3 * ChunkBytes, 0x100).has_value(), "the chunks around the release stay resident");
    auto taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].guest == guest.base + 3 * ChunkBytes, "a pending upload into a released chunk is dropped, the others stay");
    Expect(uploads.Prepare(guest.base + ChunkBytes, 2 * ChunkBytes, 2), "the released span is made resident again");
    taken = uploads.Take();
    Expect(taken.size() == 1 && taken[0].offset == guest.Mirror(ChunkBytes) && taken[0].bytes.size() == 2 * ChunkBytes && std::memcmp(taken[0].bytes.data(), guest.At(ChunkBytes), 2 * ChunkBytes) == 0, "chunks bound again are uploaded in full");
    Expect(uploads.Release(std::vector<GuestSpan>{{guest.base, ChunkBytes - 1}}, {}).empty() && Residency::Unbinds() == unbindsBefore + 1, "a span smaller than a chunk releases nothing");
}

void testReleaseKeepsExcludedAndSharedChunks() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    residency.Add(guest.base, 2 * ChunkBytes + 0x8000);
    residency.Add(guest.base + 2 * ChunkBytes + 0x8000, ChunkBytes + 0x8000);
    Expect(uploads.Prepare(guest.base, 2 * ChunkBytes + 0x8000, 1) && uploads.Prepare(guest.base + 2 * ChunkBytes + 0x8000, ChunkBytes + 0x8000, 1), "both ranges are made resident");
    uploads.Take();
    const std::vector<GuestSpan> excluded{{guest.base + ChunkBytes + 0x100, 0x10}};
    const auto released = uploads.Release(std::vector<GuestSpan>{{guest.base, 4 * ChunkBytes}}, excluded);
    Expect(released.size() == 2 && released[0].address == guest.base && released[0].size == ChunkBytes && released[1].address == guest.base + 3 * ChunkBytes, "a chunk that overlaps an excluded span and a chunk two ranges share stay bound");
    Expect(residency.Translate(guest.base + ChunkBytes, 0x8000 + ChunkBytes).has_value() && residency.Translate(guest.base + 2 * ChunkBytes + 0x8000, 0x8000).has_value(), "the kept chunks still translate");
}

void testGuardedDirtyUploadSkipsNewerGpuWrite() {
    auto& core = MemoryCore::Get();
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency, nullptr, &core.Written());
    GuestBlock guest;
    const auto base = guest.base;
    residency.Add(base, ChunkBytes);
    Expect(uploads.Prepare(base, PageBytes, 1), "guarded upload test page is resident");
    static_cast<void>(uploads.Take());
    core.Written().Discard(base, PageBytes);
    const auto beforeSeq = core.Written().Capture(0u).sequence;
    static_cast<void>(core.Written().Note(base + 0x100, 0x80, 10));
    uploads.NoteDirtyUnlessWrittenAfter(std::array{DirtyRange{base, PageBytes}}, beforeSeq);
    std::vector<FlatUpload> flat;
    UploadByteSlab slab;
    uploads.TakeFlat(flat, slab);
    core.Written().Discard(base, PageBytes);
    Expect(flat.size() == 2u &&
           flat[0].guest == base && flat[0].dataSize == 0x100 &&
           flat[1].guest == base + 0x180 && flat[1].dataSize == PageBytes - 0x180,
           "guarded dirty upload carves out ranges written by the GPU after capture sequence");
    const auto beforeDispatchSeq = core.Written().Capture(0u).sequence;
    uploads.NoteDirtyUnlessWrittenAfter(std::array{DirtyRange{base, PageBytes}}, beforeDispatchSeq);
    static_cast<void>(core.Written().Note(base, PageBytes, 11));
    uploads.TakeFlat(flat, slab);
    core.Written().Discard(base, PageBytes);
    Expect(flat.size() == 1u && flat[0].guest == base && flat[0].dataSize == PageBytes,
           "already-queued guarded CPU upload is preserved when a later dispatch notes a GPU write before RecordUploads");
}

void testRunsOfOnePageUploadLikeSingleRanges() {
    auto& core = MemoryCore::Get();
    GuestBlock guest;
    const auto base = guest.base;
    for (std::size_t i = 0; i < 2 * ChunkBytes; ++i) *guest.At(i) = static_cast<std::byte>((i * 37u) ^ (i >> 8u));
    std::vector<DirtyRange> runs;
    for (std::uint64_t page = 0; page < 6; ++page) {
        for (std::uint64_t at = page; at + 5 < PageBytes; at += 61 + page) runs.push_back({base + page * PageBytes + at, 1 + at % 5});
    }
    runs.push_back({base + 7 * PageBytes - 8, 16});
    runs.push_back({base + 7 * PageBytes + 32, 4});
    runs.push_back({base + 8 * PageBytes, 2 * PageBytes});
    runs.push_back({base + ChunkBytes + 16, 4});
    runs.push_back({base + ChunkBytes + 64, 4});
    Expect(SamePageRuns(runs) > 1u && SamePageRuns(std::span(runs).last(3)) == 1u && SamePageRuns(std::span(runs).last(2)) == 2u, "runs of one page are counted");
    Expect(SamePageRuns(std::array{DirtyRange{base + 64, 8}, DirtyRange{base + 32, 8}}) == 1u, "runs out of order are not grouped");
    core.Written().Discard(base, 2 * ChunkBytes);
    const auto before = core.Written().Capture(0u).sequence;
    static_cast<void>(core.Written().Note(base + 2 * PageBytes + 0x100, 0x80, 10));
    struct Result {
        std::vector<FlatUpload> flat;
        UploadByteSlab bytes;
        UploadCounts counts;
    };
    const auto take = [&](bool together, bool guarded) {
        FakeDevice device;
        Residency residency(device, 0);
        ResidentUploads uploads(residency, nullptr, &core.Written());
        residency.Add(base, 2 * ChunkBytes);
        Expect(uploads.PrepareFilled(base, ChunkBytes, 1), "run test chunk is resident");
        const auto note = [&](std::span<const DirtyRange> part) {
            if (guarded) uploads.NoteDirtyUnlessWrittenAfter(part, before);
            else uploads.NoteDirty(part);
        };
        if (together) note(runs);
        else for (const auto& run : runs) note({&run, 1u});
        Result result;
        result.counts = uploads.Counts();
        uploads.TakeFlat(result.flat, result.bytes);
        return result;
    };
    for (const bool guarded : {false, true}) {
        const auto single = take(false, guarded);
        const auto grouped = take(true, guarded);
        bool same = single.flat.size() == grouped.flat.size() && !single.flat.empty() && single.counts.dirtyUploads == grouped.counts.dirtyUploads &&
                    single.counts.dirtyBytes == grouped.counts.dirtyBytes && single.counts.skippedBytes == grouped.counts.skippedBytes;
        for (std::size_t i = 0; same && i < single.flat.size(); ++i) {
            const auto& left = single.flat[i];
            const auto& right = grouped.flat[i];
            same = left.guest == right.guest && left.offset == right.offset && left.dataSize == right.dataSize &&
                   std::memcmp(single.bytes.Data() + left.dataOffset, grouped.bytes.Data() + right.dataOffset, left.dataSize) == 0 &&
                   std::memcmp(guest.At(left.guest - base), grouped.bytes.Data() + right.dataOffset, left.dataSize) == 0;
        }
        Expect(same, "runs of one page queue the same uploads together as one at a time");
    }
    std::vector<DirtyRange> single;
    for (const auto& run : runs) {
        for (const auto& kept : core.WithoutGpuWritten({&run, 1u})) single.push_back(kept);
    }
    const auto grouped = core.WithoutGpuWritten(runs);
    core.Written().Discard(base, 2 * ChunkBytes);
    Expect(std::ranges::equal(single, grouped, [](const DirtyRange& left, const DirtyRange& right) { return left.address == right.address && left.size == right.size; }),
           "runs of one page lose the same GPU-written bytes together as one at a time");
}

void testUnrelatedAllocationDoesNotDeferUpload() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency);
    GuestBlock guest;
    const auto base = guest.base;
    struct UnrelatedBump {
        static const std::byte* Resolve(std::uint64_t address, std::size_t) {
            static bool bump = false;
            bump = !bump;
            if (bump) GuestAllocations::GuestAllocationsInvalidate_nid_postfix(0x10000000ull, PageBytes);
            return reinterpret_cast<const std::byte*>(address);
        }
    };
    uploads.SetView(UnrelatedBump::Resolve);
    std::memset(guest.At(0), 0x6a, PageBytes);
    residency.Add(base, ChunkBytes);
    Expect(uploads.PrepareFilled(base, ChunkBytes, 1), "unrelated bump chunk bound");
    uploads.NoteDirty(std::array{DirtyRange{base, PageBytes}});
    std::vector<FlatUpload> flat;
    UploadByteSlab bytes;
    uploads.TakeFlat(flat, bytes);
    Expect(flat.size() == 1u && flat[0].guest == base && flat[0].dataSize == PageBytes &&
               bytes.Data()[flat[0].dataOffset] == std::byte{0x6a},
           "unrelated allocation or mapping bump does not defer a dirty page upload");
}

void testPromoteDeferredWithoutEvict() {
    FakeDevice device;
    Residency residency(device, 0);
    ResidentUploads uploads(residency, UploadViews::Committed);
    UploadViews views;
    UploadViews::current = &views;
    uploads.SetView(UploadViews::Resolve);
    const auto base = views.original.base;
    const auto missing = base + PageBytes;
    std::memset(views.original.At(0), 0x21, ChunkBytes);
    std::memset(views.replacement.At(0), 0x73, ChunkBytes);
    residency.Add(base, ChunkBytes);
    Expect(uploads.PrepareFilled(base, ChunkBytes, 1), "deferred promote chunk bound");
    uploads.NoteDirty(std::array{DirtyRange{missing, PageBytes}});
    Expect(uploads.Take().empty() && !uploads.Pending(), "failed read defers without spinning in frame");
    views.moving = false;
    std::memset(views.replacement.At(PageBytes), 0x74, PageBytes);
    uploads.PromoteDeferred();
    Expect(uploads.Pending(), "PromoteDeferred makes deferred pages due without Evict");
    std::vector<FlatUpload> flat;
    UploadByteSlab bytes;
    uploads.TakeFlat(flat, bytes);
    Expect(flat.size() == 1u && flat[0].guest == missing && flat[0].dataSize == PageBytes &&
               bytes.Data()[flat[0].dataOffset] == std::byte{0x74},
           "PromoteDeferred uploads the deferred page on the next TakeFlat");
    UploadViews::current = nullptr;
}

int main() {
    testUnrelatedAllocationDoesNotDeferUpload();
    testPromoteDeferredWithoutEvict();
    testRejectedEvictionKeepsBytesAndSlot();
    testRejectedRemovePreservesSharedHolder();
    testReleaseKeepsPendingSlices();
    testBusyUploadReceipts();
    testGuardedDirtyUploadSkipsNewerGpuWrite();
    testRunsOfOnePageUploadLikeSingleRanges();
    testSupersededUpload(false);
    testSupersededUpload(true);
    testChangingUploadView(true);
    testChangingUploadView(false);
    testPartialUploadRelease();
#if defined(_WIN32) || defined(__linux__)
    testUnavailableUpload(false);
    testUnavailableUpload(true);
#endif
    testReleasedChunksAreUploadedAgainWhenNeeded();
    testReleaseKeepsExcludedAndSharedChunks();
    testHeldPrefixStopsAtTheFirstUnboundChunk();
    testServedRangeReplacesUnboundRanges();
    testFullUploadsReadCommittedPagesOnly();
    testDirtyUploadsSkipUnreadablePages();
    testUploadsFollowResidency();
    testDirtyRangesAcrossRangeEdgesUploadTheirResidentPart();
    testEvictionDropsPendingUploads();
    testAddBindsNothing();
    testMakeResidentBindsCoveringChunks();
    testEvictionTakesTheOldestRange();
    testEvictionKeepsVetoedRanges();
    testRemoveReturnsChunks();
    testFailedBindKeepsChunksFree();
    testRemovedRangesKeepTheMirror();
    testSpansAcrossAdjacentRangesTranslate();
    testCoverFillsTheGapsBetweenRanges();
    testSpansOverSeveralRangesAreMadeResidentTogether();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified residency tests passed\n");
    return 0;
}
