#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_LANDINGLIST_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_LANDINGLIST_HPP

#include "prx/libSceAgcDriver/Unified/include/LandingBytes.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Sections.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

class LandingList {
public:
    static constexpr std::size_t MostPayload = std::size_t{1} << 20u;
    static constexpr std::uint64_t WindowPage = 4096;
    static constexpr std::uint64_t WindowBytes = std::uint64_t{1} << 18u;
    static constexpr std::size_t GatheredBytes = std::size_t{1} << 16u;
    static constexpr std::size_t PartsTogether = 64;

    struct Stamp {
        VkQueryPool pool = VK_NULL_HANDLE;
        std::uint32_t query = 0;
        std::uint64_t serial = 0;
        Graphics::GpuClock::Mapping clock{};
        std::size_t entry = 0;
        bool read = false;
    };

    LandingList() = default;
    ~LandingList() { Clear(); }
    LandingList(const LandingList&) = delete;
    LandingList& operator=(const LandingList&) = delete;

    [[nodiscard]] static std::shared_ptr<LandingList> Make();
    [[nodiscard]] bool Takes(std::size_t bytes) const { return payload.empty() || payload.size() + bytes <= MostPayload; }
    [[nodiscard]] bool TakesSamples(const Record::SampleLanding& landing) const { return samples == nullptr || samples == landing.slots; }
    [[nodiscard]] bool TakesFirstLabel() { return !std::exchange(labels, true); }

    void AddLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t opcode);
    [[nodiscard]] bool UpdateOpenLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t opcode);
    void AddBytes(std::uint64_t address, std::span<const std::byte> bytes, std::uint32_t opcode);
    void AddSamples(std::uint64_t address, const Record::SampleLanding& landing, std::uint32_t blocks);
    void AddStamp(const Graphics::Context& context, std::uint64_t address, std::uint32_t bytes, std::uint32_t opcode, Stamp stamp);
    [[nodiscard]] bool AddInterrupt(std::uint32_t queue, std::uint32_t interrupt);

    void ReadStamps();
    void Land(TickClock::time_point done);
    void Clear();

private:
    enum class Kind : std::uint8_t { Label, Bytes, Samples, Stamp, Interrupt, Gone };

    struct Entry {
        std::uint64_t address = 0;
        std::uint64_t value = 0;
        std::uint32_t length = 0;
        std::uint16_t blocks = 0;
        std::uint8_t opcode = 0;
        Kind kind = Kind::Gone;

        [[nodiscard]] bool IsData() const { return kind == Kind::Bytes || kind == Kind::Samples; }
    };
    static_assert(sizeof(Entry) == 24u);

    struct Raised {
        std::uint32_t interrupt = 0;
        std::size_t entry = 0;
        TickClock::time_point stored{};
    };

    struct Spare {
        static constexpr std::size_t Most = 8;
        static constexpr std::size_t KeptEntries = std::size_t{1} << 16u;

        SrwMutex mutex;
        std::vector<std::unique_ptr<LandingList>> lists;
    };

    static Spare& spare() {
        static auto& held = *new Spare();
        return held;
    }

    static void giveBack(LandingList* list);
    [[nodiscard]] std::span<const std::byte> bytesOf(const Entry& entry) const;
    void put(const Entry& entry);
    struct Piece {
        std::uint64_t address = 0;
        std::size_t at = 0;
        std::size_t bytes = 0;
        bool stores = false;
    };
    struct Place {
        std::uint64_t page = ~std::uint64_t{0};
        std::byte* view = nullptr;
    };

    [[nodiscard]] std::size_t joinData(std::size_t from);
    void addPiece(std::uint64_t address, std::span<const std::byte> bytes, bool stores);
    [[nodiscard]] std::span<const std::byte> bytesOf(const Piece& piece) const { return std::span<const std::byte>(gathered).subspan(piece.at, piece.bytes); }
    [[nodiscard]] std::byte* viewOf(std::uint64_t page);
    [[nodiscard]] bool addParts(const Piece& piece);
    [[nodiscard]] std::size_t landInParts(std::size_t from);
    [[nodiscard]] std::size_t landWindow(std::size_t from);
    void landPieces(std::size_t end);
    static void landAlone(std::uint64_t address, std::span<const std::byte> bytes);
    void landInterrupt(std::size_t at, TickClock::time_point done) const;
    void finishStores(std::size_t end);
    void finishStamp(Stamp& stamp, std::optional<std::uint64_t> value) const;
    static constexpr std::size_t OpenLabelSlots = 128;

    struct OpenLabelSlot {
        std::uint64_t key = 0;
        std::uint32_t entry = 0;
        std::uint32_t generation = 0;
    };

    void invalidateOpenLabels();
    void trackOpenLabel(std::uint64_t address, std::size_t size, std::size_t entryIndex);
    void dropSamples();

    std::vector<Entry> entries;
    std::array<OpenLabelSlot, OpenLabelSlots> openLabels{};
    std::uint32_t openLabelGeneration = 1;
    std::vector<std::byte> payload;
    std::vector<Stamp> stamps;
    std::vector<Raised> raised;
    std::shared_ptr<Record::SampleSlots> samples;
    std::uint64_t dumps = 0;
    LandingBytes joined;
    std::vector<Piece> pieces;
    std::vector<MemoryCore::StorePart> parts;
    std::vector<std::size_t> partsUpTo;
    std::vector<std::shared_ptr<const GuestAllocations::Range>> leases;
    Place place;
    std::size_t landed = 0;
    bool direct = false;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> dropped;
    std::vector<std::byte> gathered;
    std::vector<GuestMemory::StorePiece> stores;
    std::size_t nextStamp = 0;
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetQueryPoolResults results = nullptr;
    bool labels = false;
};

}

}

#endif
