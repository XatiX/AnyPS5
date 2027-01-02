#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_ROW_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_ROW_HPP

#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Runner.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

class Runner::Row final : public Record::RunSteps {
public:
    Row(Runner& runner, VulkanDevice& device, const Item& first) : runner(runner), device(device), waiting(QueueFor(runner.queue)) {
        runner.rowBrokeDispatch = false;
        items[0] = &first;
        places[0] = 0u;
        const auto most = 1u + (first.pack != nullptr && first.guards.empty() ? waiting.Following(first, std::span(items).subspan(1u), true, std::span(places).subspan(1u)) : std::size_t{0});
        for (; count < most; ++count) {
            auto& next = run[count];
            next = {&items[count]->resolved, &*items[count]->parameters, items[count]->pack.get(), items[count]->packDraw, &items[count]->pack, {}, false};
            if (count != 0u && !collect(next)) break;
        }
    }
    Row(const Row&) = delete;
    Row& operator=(const Row&) = delete;
    ~Row() {
        runner.rowBrokeDispatch = false;
        runner.flushRowLabels();
        flushRowCounters();
        if (std::exchange(runner.owesWake, false)) noteLabelChange(true);
    }

    [[nodiscard]] std::span<const Record::RunDraw> Draws() const { return std::span(run).first(count); }

    void Prefetch(std::size_t index) override {
        if (!Touches::Enabled()) return;
        Touches::Upcoming upcoming;
        if (stored == 0u) waiting.LookAhead(upcoming, index);
        else lookAhead(upcoming, index);
        Touches::Prefetch(upcoming);
    }

    void PassStores(std::size_t index) override {
        runner.drawnSinceSeal = true;
        runner.inRow = true;
        const auto to = places[index];
        for (std::size_t place = behind(index); place < to;) {
            const auto& item = waiting.At(place);
            if (item.operation.kind == OpKind::LabelStore && item.operation.rowLabel) {
                auto end = place + 1u;
                while (end < to && waiting.At(end).operation.kind == OpKind::LabelStore && waiting.At(end).operation.rowLabel) ++end;
                runner.passRowLabels(device, waiting, place, end);
                place = end;
                continue;
            }
            if (item.operation.kind != OpKind::Marker) runner.flushRowLabels();
            runner.passInRow(device, item);
            ++place;
        }
        runner.inRow = false;
        passed = places[index];
        reached = index;
    }

    void Leave(std::size_t recorded) {
        runner.flushRowLabels();
        flushRowCounters();
        if (std::exchange(runner.owesWake, false)) noteLabelChange(true);
        if (reached != recorded) runner.drawnSinceSeal = true;
        const auto done = std::max<std::size_t>(passed, behind(recorded));
        if (done == 0u) return;
        runner.reached = &waiting.At(done - 1u);
        runner.opsSinceKeep += static_cast<std::uint32_t>(done);
        waiting.Skip(done);
    }

private:
    static constexpr std::size_t MostStores = 4 * Record::MostRunDraws;

    void flushRowCounters() {
        if (!runner.rowSampleRanges.empty()) {
            for (const auto& [begin, end] : runner.rowSampleRanges) {
                if (end > begin) Events::Shared().Note(begin, end - begin, 0, "sample dumps");
            }
            runner.rowSampleRanges.clear();
        }
        if (const auto n = std::exchange(runner.rowLabels, 0u); n != 0u) totals().labels.fetch_add(n, std::memory_order_relaxed);
        if (const auto n = std::exchange(runner.rowSampleDumps, 0u); n != 0u) totals().sampleDumps.fetch_add(n, std::memory_order_relaxed);
    }

    [[nodiscard]] std::size_t behind(std::size_t index) const { return index < 2u ? 0u : places[index - 1u] + 1u; }

    [[nodiscard]] bool collect(Record::RunDraw& next) {
        const auto from = stored;
        bool anyNonMarker = false;
        for (std::size_t place = behind(count); place < places[count]; ++place) {
            const auto& item = waiting.At(place);
            const auto& operation = item.operation;
            next.apart = true;
            if (operation.kind == OpKind::Marker) continue;
            anyNonMarker = true;
            if (operation.size == 0u || operation.plainRelease || (!item.words.empty() && Pm4::PlainRelease(item.words))) continue;
            if (stored != from) {
                auto& last = stores[stored - 1u];
                if (operation.address <= last.address + last.bytes && last.address <= operation.address + operation.size) {
                    const auto end = std::max(last.address + last.bytes, operation.address + operation.size);
                    last.address = std::min(last.address, operation.address);
                    last.bytes = end - last.address;
                    ++last.count;
                    continue;
                }
            }
            if (stored == stores.size()) return false;
            stores[stored++] = {operation.address, operation.size, 1u};
        }
        next.onlyMarkers = next.apart && !anyNonMarker;
        next.stores = std::span<const Record::RunStore>(stores).subspan(from, stored - from);
        return true;
    }

    void lookAhead(Touches::Upcoming& upcoming, std::size_t index) const {
        constexpr std::size_t DrawAhead = 2;
        constexpr std::size_t PackAhead = 3;
        if (index + PackAhead < count) {
            upcoming.item = items[index + PackAhead];
            if (items[index + PackAhead]->packDraw == 0u) upcoming.pack = items[index + PackAhead]->pack.get();
        }
        if (index + DrawAhead < count) upcoming.draw = items[index + DrawAhead]->resolved.get();
        if (index + 1u < count) upcoming.listed = items[index + 1u]->resolved.get();
    }

    Runner& runner;
    VulkanDevice& device;
    RecordQueue& waiting;
    std::array<const Item*, Record::MostRunDraws> items;
    std::array<std::uint32_t, Record::MostRunDraws> places;
    std::array<Record::RunDraw, Record::MostRunDraws> run;
    std::array<Record::RunStore, MostStores> stores;
    std::size_t count = 0;
    std::size_t stored = 0;
    std::size_t passed = 0;
    std::size_t reached = 0;
};

}

}

#endif
