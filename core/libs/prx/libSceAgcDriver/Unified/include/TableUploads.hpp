#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLEUPLOADS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_TABLEUPLOADS_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Unified::Tables {

inline constexpr std::size_t PreparedUploadBytes = std::size_t{64} << 20u;
inline constexpr std::size_t SpareUploadBytes = std::size_t{96} << 20u;
inline constexpr std::size_t UploadBlockFloor = 4096;
inline constexpr std::size_t PreparedUploadWords = 8192;

struct UploadBlock {
    std::shared_ptr<void> owner;
    std::span<std::byte> bytes;

    explicit operator bool() const { return owner != nullptr; }
};

struct UploadCounts {
    std::uint64_t prepared = 0;
    std::uint64_t taken = 0;
    std::uint64_t dropped = 0;
    std::uint64_t refused = 0;
    std::size_t preparedBytes = 0;
    std::size_t spareBytes = 0;
};

class Uploads;

class Upload {
public:
    Upload(Uploads& pool, std::uint64_t id, std::size_t words) : pool(pool), id(id), words(words) {}
    ~Upload();
    Upload(const Upload&) = delete;
    Upload& operator=(const Upload&) = delete;

    [[nodiscard]] std::size_t Words() const { return words; }

private:
    friend class Uploads;
    Uploads& pool;
    std::uint64_t id;
    std::size_t words;
};

class Uploads {
public:
    using Make = std::function<UploadBlock(std::size_t bytes)>;

    explicit Uploads(std::size_t preparedBudget = PreparedUploadBytes, std::size_t spareBudget = SpareUploadBytes) : preparedBudget(preparedBudget), spareBudget(spareBudget) {}
    static Uploads& Get();
    [[nodiscard]] static std::size_t BlockBytes(std::size_t words);

    void Attach(Make source);
    void Detach();
    [[nodiscard]] std::shared_ptr<Upload> Prepare(std::span<const std::uint32_t> words, std::size_t room, std::size_t patchAt, std::uint32_t patch);
    [[nodiscard]] UploadBlock Take(const Upload& upload);
    [[nodiscard]] UploadBlock Spare(std::size_t bytes);
    bool Recycle(UploadBlock block);
    [[nodiscard]] UploadCounts Counts() const;

private:
    friend class Upload;
    void drop(std::uint64_t id);
    [[nodiscard]] UploadBlock spareLocked(std::size_t bytes);
    [[nodiscard]] bool recycleLocked(UploadBlock& block);

    mutable SrwMutex mutex;
    std::size_t preparedBudget;
    std::size_t spareBudget;
    std::shared_ptr<const Make> make;
    std::unordered_map<std::uint64_t, UploadBlock> prepared;
    std::unordered_map<std::size_t, std::vector<UploadBlock>> spares;
    std::uint64_t nextId = 1;
    std::size_t writers = 0;
    UploadCounts counts;
};

}

#endif
