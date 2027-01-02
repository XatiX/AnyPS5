#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDAHEAD_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDAHEAD_HPP

#include <atomic>
#include <cstdint>
#include <memory>

namespace AgcDriver::Unified::RecordAhead {

inline std::atomic<std::uint64_t>& Detachments() noexcept {
    static std::atomic<std::uint64_t> count{0};
    return count;
}

struct FoundPipeline {
    std::uint64_t detachments = 0;
    std::uint64_t device = 0;
    std::uint64_t heap = 0;
    std::uint64_t mainLayout = 0;
    std::uint64_t fragmentLayout = 0;
    std::uint64_t hash = 0;
    std::weak_ptr<void> pipeline;
    std::uint64_t shape = 0;
    bool namesBuffers = false;
    const FoundPipeline* before = nullptr;

    [[nodiscard]] bool Current() const noexcept { return detachments == Detachments().load(std::memory_order_acquire); }
};

class PipelineSlot {
public:
    PipelineSlot() = default;
    PipelineSlot(const PipelineSlot&) noexcept {}
    PipelineSlot& operator=(const PipelineSlot&) noexcept { return *this; }
    ~PipelineSlot() { clear(); }

    [[nodiscard]] const FoundPipeline* Get() const noexcept {
        const auto* const found = held.load(std::memory_order_acquire);
        return found != nullptr && found->Current() ? found : nullptr;
    }
    template <typename... Args>
    void Emplace(Args&&... args) const {
        const auto* last = held.load(std::memory_order_acquire);
        if (last != nullptr && last->Current()) return;
        if (last == nullptr && !inlineClaimed.exchange(true, std::memory_order_acq_rel)) {
            inlineStorage = FoundPipeline{std::forward<Args>(args)...};
            if (held.compare_exchange_strong(last, &inlineStorage, std::memory_order_acq_rel, std::memory_order_acquire)) return;
            inlineStorage = {};
        }
        Publish(std::make_unique<FoundPipeline>(std::forward<Args>(args)...));
    }
    void Publish(std::unique_ptr<FoundPipeline> made) const noexcept {
        const auto* last = held.load(std::memory_order_acquire);
        if (last != nullptr && last->Current()) return;
        made->before = last;
        if (held.compare_exchange_strong(last, made.get(), std::memory_order_acq_rel, std::memory_order_acquire)) static_cast<void>(made.release());
        else made->before = nullptr;
    }
    void Clear() noexcept { clear(); }

private:
    void clear() noexcept {
        const auto* node = held.exchange(nullptr, std::memory_order_acq_rel);
        while (node != nullptr) {
            const auto* prev = node->before;
            if (node != &inlineStorage) delete node;
            node = prev;
        }
        inlineStorage = {};
        inlineClaimed.store(false, std::memory_order_release);
    }

    mutable std::atomic<const FoundPipeline*> held{nullptr};
    mutable std::atomic<bool> inlineClaimed{false};
    mutable FoundPipeline inlineStorage;
};

[[nodiscard]] bool OnBuilders();

}

#endif
