#include "prx/libSceAgcDriver/Unified/include/TableUploads.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

namespace AgcDriver::Unified::Tables {

Upload::~Upload() {
    pool.drop(id);
}

Uploads& Uploads::Get() {
    static Uploads& uploads = *new Uploads();
    return uploads;
}

std::size_t Uploads::BlockBytes(std::size_t words) {
    return std::bit_ceil(std::max(words * sizeof(std::uint32_t), UploadBlockFloor));
}

void Uploads::Attach(Make source) {
    std::lock_guard lock(mutex);
    make = std::make_shared<const Make>(std::move(source));
}

void Uploads::Detach() {
    for (;;) {
        {
            std::lock_guard lock(mutex);
            make = nullptr;
            if (writers == 0u) {
                prepared.clear();
                spares.clear();
                counts.preparedBytes = 0;
                counts.spareBytes = 0;
                return;
            }
        }
        std::this_thread::yield();
    }
}

UploadBlock Uploads::spareLocked(std::size_t bytes) {
    const auto found = spares.find(bytes);
    if (found == spares.end() || found->second.empty()) return {};
    auto block = std::move(found->second.back());
    found->second.pop_back();
    counts.spareBytes -= bytes;
    return block;
}

bool Uploads::recycleLocked(UploadBlock& block) {
    const auto bytes = block.bytes.size();
    if (make == nullptr || counts.spareBytes + bytes > spareBudget) return false;
    counts.spareBytes += bytes;
    spares[bytes].push_back(std::move(block));
    return true;
}

std::shared_ptr<Upload> Uploads::Prepare(std::span<const std::uint32_t> words, std::size_t room, std::size_t patchAt, std::uint32_t patch) {
    const auto total = words.size() + room;
    const auto bytes = BlockBytes(total);
    UploadBlock block;
    std::shared_ptr<const Make> source;
    std::uint64_t id = 0;
    {
        std::lock_guard lock(mutex);
        if (make == nullptr) return nullptr;
        if (counts.preparedBytes + bytes > preparedBudget) {
            counts.refused++;
            return nullptr;
        }
        counts.preparedBytes += bytes;
        writers++;
        id = nextId++;
        block = spareLocked(bytes);
        source = make;
    }
    if (!block) {
        try {
            block = (*source)(bytes);
        } catch (...) {
            block = {};
        }
    }
    const bool ready = block && block.bytes.size() == bytes;
    if (ready) {
        CpuCacheProfile::CopyNonTemporal(block.bytes.data(), words.data(), words.size_bytes());
        if (patchAt < words.size()) std::memcpy(block.bytes.data() + patchAt * sizeof(std::uint32_t), &patch, sizeof(patch));
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    std::lock_guard lock(mutex);
    writers--;
    if (!ready) {
        counts.preparedBytes -= bytes;
        counts.refused++;
        return nullptr;
    }
    prepared.emplace(id, std::move(block));
    counts.prepared++;
    return std::make_shared<Upload>(*this, id, total);
}

UploadBlock Uploads::Take(const Upload& upload) {
    std::lock_guard lock(mutex);
    const auto found = prepared.find(upload.id);
    if (found == prepared.end()) return {};
    auto block = std::move(found->second);
    prepared.erase(found);
    counts.preparedBytes -= block.bytes.size();
    counts.taken++;
    return block;
}

UploadBlock Uploads::Spare(std::size_t bytes) {
    std::lock_guard lock(mutex);
    return spareLocked(bytes);
}

bool Uploads::Recycle(UploadBlock block) {
    if (!block) return true;
    std::lock_guard lock(mutex);
    return recycleLocked(block);
}

void Uploads::drop(std::uint64_t id) {
    UploadBlock block;
    std::lock_guard lock(mutex);
    const auto found = prepared.find(id);
    if (found == prepared.end()) return;
    block = std::move(found->second);
    prepared.erase(found);
    counts.preparedBytes -= block.bytes.size();
    counts.dropped++;
    static_cast<void>(recycleLocked(block));
}

UploadCounts Uploads::Counts() const {
    std::lock_guard lock(mutex);
    return counts;
}

}
