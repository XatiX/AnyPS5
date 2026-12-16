#include "UnifiedSparseMock.hpp"
#include <algorithm>

namespace {

int run(std::string_view mode) {
    const bool burst = mode == "burst_recycled" || mode == "burst_distinct";
    const bool recycled = mode == "recycled" || mode == "burst_recycled";
    require(burst || recycled || mode == "distinct", "unknown mode");
    const auto context = mockContext();
    auto& service = ResidencyService::Get();
    service.SetBatchedBinds(true);
    require(service.Attach(context), "attach failed");
    const auto address = reinterpret_cast<std::uintptr_t>(guest.data());
    service.Add(address, ChunkBytes);
    guest.fill(std::byte{0xaa});
    expected = guest;
    require(service.Prepare(address, ChunkBytes), "prepare failed");
    const auto span = service.Translate(address, ChunkBytes);
    require(span.has_value(), "missing destination");
    probe.target = reinterpret_cast<VkBuffer>(span->handle);
    probe.offset = span->offset;
    const auto first = handle<VkCommandBuffer>();
    std::vector<std::shared_ptr<void>> finished;
    require(service.Record(first, finished) == 1 && finished.size() == 1 && probe.exact == 1, "first hold failed");
    const auto allocation = probe.source;
    const auto capacity = probe.buffers.at(allocation).size;
    require(probe.sourceOffset == 0 && capacity >= 4 * ChunkBytes && capacity % ChunkBytes == 0, "unexpected staging geometry");
    finished.clear();
    const std::array dirty{DirtyRange{address, ChunkBytes}};
    const auto record = [&](VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept, std::byte value) {
        guest.fill(value);
        expected = guest;
        service.NoteDirty(dirty);
        require(service.Record(commands, kept) == 1 && probe.exact == probe.copies, "dirty upload failed");
    };
    std::vector<std::shared_ptr<void>> pending;
    const auto next = recycled ? first : handle<VkCommandBuffer>();
    if (burst) {
        alignas(ChunkBytes) static std::array<std::byte, ChunkBytes> isolated;
        isolated.fill(std::byte{0xbb});
        expected = isolated;
        const auto other = reinterpret_cast<std::uintptr_t>(isolated.data());
        service.Add(other, ChunkBytes);
        require(service.Prepare(other, ChunkBytes), "isolated prepare failed");
        const auto destination = service.Translate(other, ChunkBytes);
        require(destination && (destination->handle != span->handle || destination->offset != span->offset), "destinations alias");
        probe.target = reinterpret_cast<VkBuffer>(destination->handle);
        probe.offset = destination->offset;
        require(service.Record(next, pending) == 1 && probe.copies == 2 && probe.exact == 2, "isolated copy failed");
        probe.target = reinterpret_cast<VkBuffer>(span->handle);
        probe.offset = span->offset;
    } else {
        record(next, pending, std::byte{0xbb});
    }
    const auto offset = probe.sourceOffset;
    require(probe.source == allocation && offset == ChunkBytes, "expected second slice");
    const auto memory = probe.buffers.at(allocation).memory;
    record(next, pending, std::byte{0xbd});
    require(probe.source == allocation && probe.sourceOffset == 2 * ChunkBytes, "expected third slice");
    bool overlap = false;
    for (std::size_t index = 3; index <= 2 * (capacity / ChunkBytes) + 1; ++index) {
        if (burst) record(next, pending, std::byte{0xcc});
        else record(handle<VkCommandBuffer>(), finished, std::byte{0xcc});
        if (probe.buffers.at(probe.source).memory == memory && probe.sourceOffset == offset) overlap = true;
        if (!burst) finished.clear();
    }
    const auto& bytes = probe.memory.at(memory);
    const bool intact = std::all_of(bytes.begin() + offset, bytes.begin() + offset + ChunkBytes, [](std::byte value) { return value == std::byte{0xbb}; });
    const auto holds = pending.size();
    std::printf("recycled=%d holds=%zu overlap=%d intact=%d copies=%u\n", recycled, holds, overlap, intact, probe.copies);
    pending.clear();
    probe.teardown = true;
    service.Detach();
    require(probe.copies == 2 * (capacity / ChunkBytes) + 2, "wrong number of copies");
    require(holds == (burst ? 3u : 1u) && !overlap && intact, "pending batch lost its staging slice");
    return 0;
}

}

int main(int argc, char** argv) {
    try {
        require(argc == 2, "expected one mode");
        return run(argv[1]);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
