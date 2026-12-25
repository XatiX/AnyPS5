#include "prx/libSceAgcDriver/Unified/include/ConsumePublishes.hpp"
#include "prx/libSceAgcDriver/Unified/include/ConsumeTickets.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

using Range = std::pair<std::uint64_t, std::uint64_t>;

constexpr std::uint64_t Base = 0x100000000ull;

Range pagesAt(std::uint64_t first, std::uint64_t count) {
    return {Base + first * PageBytes, Base + (first + count) * PageBytes};
}

template <typename TPublish>
class Publisher {
public:
    explicit Publisher(TPublish publish)
        : thread([this, publish] {
              {
                  ConsumePublishes::Scope scope;
                  publish(scope);
                  announced.store(true, std::memory_order_release);
                  while (!release.load(std::memory_order_acquire)) std::this_thread::yield();
                  queued.store(true, std::memory_order_release);
              }
          }) {
        while (!announced.load(std::memory_order_acquire)) std::this_thread::yield();
    }
    ~Publisher() {
        Release();
        thread.join();
    }
    void Release() { release.store(true, std::memory_order_release); }
    [[nodiscard]] bool Queued() const { return queued.load(std::memory_order_acquire); }

private:
    std::atomic<bool> announced{false};
    std::atomic<bool> release{false};
    std::atomic<bool> queued{false};
    std::thread thread;
};

template <typename TWait>
bool waitsForRelease(auto& publisher, TWait wait) {
    std::atomic<bool> passed{false};
    std::thread waiter([&] {
        wait();
        passed.store(true, std::memory_order_release);
    });
    const auto until = Waits::Now() + 5000000;
    while (Waits::Now() < until && !passed.load(std::memory_order_acquire)) std::this_thread::yield();
    const bool held = !passed.load(std::memory_order_acquire);
    publisher.Release();
    waiter.join();
    return held && publisher.Queued();
}

void testOnlyOverlappingRangesWait() {
    Expect(!ConsumePublishes::InFlight(), "nothing is in flight before a publish");
    const std::array<std::uint64_t, 4> taken{Base / PageBytes + 9u, Base / PageBytes + 4u, Base / PageBytes + 5u, Base / PageBytes + 20u};
    const std::array apart{pagesAt(0u, 4u), pagesAt(6u, 3u), pagesAt(10u, 10u), pagesAt(21u, 100u), Range{Base + 5u * PageBytes, Base + 5u * PageBytes}};
    Publisher publisher([&](ConsumePublishes::Scope& scope) { scope.AnnouncePages(taken); });
    Expect(ConsumePublishes::InFlight(), "a publish on another thread is in flight");
    ConsumePublishes::AwaitOver(apart);
    ConsumePublishes::AwaitOver({});
    Expect(!publisher.Queued(), "ranges beside the announced pages do not wait");
    const std::array across{pagesAt(0u, 1u), Range{Base + 6u * PageBytes - 1u, Base + 7u * PageBytes}};
    Expect(waitsForRelease(publisher, [&] { ConsumePublishes::AwaitOver(across); }), "a range over one byte of an announced page waits for the publish to end");
}

void testLaterAnnouncementsAdd() {
    const std::array<std::uint64_t, 1> first{Base / PageBytes};
    Publisher publisher([&](ConsumePublishes::Scope& scope) {
        scope.AnnouncePages(first);
        const std::array added{DirtyRange{Base + 8u * PageBytes + 0x10u, 0x20u}, DirtyRange{Base + 4u * PageBytes, 0u}};
        scope.Announce(added);
    });
    const std::array between{pagesAt(1u, 7u), pagesAt(9u, 1u)};
    ConsumePublishes::AwaitOver(between);
    Expect(!publisher.Queued(), "pages between two announcements do not wait");
    const std::array later{Range{Base + 8u * PageBytes + 0x800u, Base + 8u * PageBytes + 0x804u}};
    Expect(waitsForRelease(publisher, [&] { ConsumePublishes::AwaitOver(later); }), "a later announcement covers its whole page");
}

void testFullWaits() {
    const std::array apart{pagesAt(100u, 1u)};
    {
        Publisher publisher([](ConsumePublishes::Scope& scope) { scope.AnnounceEverything(); });
        Expect(waitsForRelease(publisher, [&] { ConsumePublishes::AwaitOver(apart); }), "a publish of everything holds every range");
    }
    {
        Publisher publisher([](ConsumePublishes::Scope&) {});
        ConsumePublishes::AwaitOver(apart);
        Expect(!publisher.Queued(), "a publish that has taken nothing yet holds no range");
        Expect(waitsForRelease(publisher, [] { ConsumePublishes::Await(); }), "a wait without ranges takes every publish in flight");
    }
    ConsumePublishes::AwaitOver(apart);
    ConsumePublishes::Await();
    Expect(!ConsumePublishes::InFlight(), "nothing stays in flight after the publishes end");
}

void testOwnScopeDoesNotWait() {
    const std::array own{pagesAt(0u, 1u)};
    ConsumePublishes::Scope scope;
    scope.AnnounceEverything();
    Expect(!ConsumePublishes::InFlight(), "a thread's own publish is not in flight for it");
    ConsumePublishes::AwaitOver(own);
    ConsumePublishes::Await();
    const std::array<std::uint64_t, 1> taken{Base / PageBytes + 1u};
    Publisher publisher([&](ConsumePublishes::Scope& other) { other.AnnouncePages(taken); });
    Expect(ConsumePublishes::InFlight(), "another thread's publish is in flight beside the own one");
    ConsumePublishes::AwaitOver(own);
    Expect(!publisher.Queued(), "the own publish does not hold a range beside the other's pages");
}

void testMorePublishesThanSlots() {
    const std::array apart{pagesAt(100u, 1u)};
    std::vector<std::unique_ptr<ConsumePublishes::Scope>> own;
    for (unsigned index = 0; index < 16u; ++index) own.push_back(std::make_unique<ConsumePublishes::Scope>());
    Publisher publisher([](ConsumePublishes::Scope&) {});
    Expect(waitsForRelease(publisher, [&] { ConsumePublishes::AwaitOver(apart); }), "a publish without a slot holds every range");
    own.push_back(std::make_unique<ConsumePublishes::Scope>());
    ConsumePublishes::AwaitOver(apart);
    own.clear();
    Expect(!ConsumePublishes::InFlight(), "publishes without a slot end too");
}

void testCleanedPagesAreQueuedAfterTheWait() {
    constexpr std::size_t Pages = 64u;
    constexpr std::uint64_t Rounds = 60000u;
    std::array<std::atomic<std::uint64_t>, Pages> cleaned{};
    std::array<std::atomic<std::uint64_t>, Pages> queued{};
    std::atomic<unsigned> running{2u};
    const auto publish = [&](std::size_t half) {
        std::uint64_t seed = 0x9e3779b97f4a7c15ull * (half + 1u);
        for (std::uint64_t round = 1; round <= Rounds; ++round) {
            seed ^= seed << 13u;
            seed ^= seed >> 7u;
            seed ^= seed << 17u;
            std::array<std::uint64_t, 3> taken{};
            for (std::size_t index = 0; index < taken.size(); ++index) taken[index] = ((seed >> (index * 8u)) % (Pages / 2u)) * 2u + half;
            ConsumePublishes::Scope scope;
            std::array<std::uint64_t, 3> announced{};
            for (std::size_t index = 0; index < taken.size(); ++index) announced[index] = Base / PageBytes + taken[index];
            scope.AnnouncePages(announced);
            for (const auto page : taken) cleaned[page].store(round, std::memory_order_release);
            for (std::uint64_t pause = 0; pause < seed % 64u; ++pause) Waits::Pause();
            for (const auto page : taken) queued[page].store(round, std::memory_order_release);
        }
        running.fetch_sub(1u, std::memory_order_release);
    };
    std::thread even(publish, 0u);
    std::thread odd(publish, 1u);
    std::uint64_t missing = 0;
    std::uint64_t missingAll = 0;
    std::uint64_t checks = 0;
    for (std::size_t page = 0; running.load(std::memory_order_acquire) != 0u; page = (page + 7u) % Pages) {
        const auto before = cleaned[page].load(std::memory_order_acquire);
        const std::array range{pagesAt(page, 1u)};
        ConsumePublishes::AwaitOver(range);
        if (queued[page].load(std::memory_order_acquire) < before) ++missing;
        if (++checks % 64u != 0u) continue;
        const auto beforeAll = cleaned[page].load(std::memory_order_acquire);
        ConsumePublishes::Await();
        if (queued[page].load(std::memory_order_acquire) < beforeAll) ++missingAll;
    }
    even.join();
    odd.join();
    Expect(checks != 0u, "the consumer ran beside the publishers");
    Expect(missing == 0u, "a page seen clean is queued once the wait over its range returns");
    Expect(missingAll == 0u, "a page seen clean is queued once the wait over everything returns");
}

void testTicketsShareAConsume() {
    ConsumeTickets tickets;
    unsigned consumes = 0;
    const auto consume = [&] { ++consumes; };
    const auto first = tickets.Take();
    const auto second = tickets.Take();
    Expect(tickets.Cover(first, consume) && consumes == 1u, "the first submission consumes");
    Expect(!tickets.Cover(second, consume) && consumes == 1u, "a submission made before the consume started is covered by it");
    const auto third = tickets.Take();
    std::uint64_t during = 0;
    Expect(tickets.Cover(third, [&] {
        ++consumes;
        during = tickets.Take();
    }) && consumes == 2u, "a submission made after the consume needs its own");
    Expect(tickets.Cover(during, consume) && consumes == 3u, "a submission made while a consume runs is not covered by it");
}

void testCoveredSubmissionsSeeTheirWrites() {
    constexpr std::uint64_t Rounds = 100000u;
    constexpr std::size_t Lanes = 3u;
    ConsumeTickets tickets;
    std::array<std::atomic<std::uint64_t>, Lanes> written{};
    std::array<std::atomic<std::uint64_t>, Lanes> consumed{};
    std::atomic<std::uint64_t> stale{0};
    std::atomic<std::uint64_t> consumes{0};
    std::vector<std::thread> threads;
    for (std::size_t lane = 0; lane < Lanes; ++lane) {
        threads.emplace_back([&, lane] {
            for (std::uint64_t round = 1; round <= Rounds; ++round) {
                written[lane].store(round, std::memory_order_relaxed);
                const auto ticket = tickets.Take();
                static_cast<void>(tickets.Cover(ticket, [&] {
                    consumes.fetch_add(1u, std::memory_order_relaxed);
                    for (std::size_t index = 0; index < Lanes; ++index) consumed[index].store(written[index].load(std::memory_order_relaxed), std::memory_order_relaxed);
                }));
                if (consumed[lane].load(std::memory_order_relaxed) < round) stale.fetch_add(1u, std::memory_order_relaxed);
            }
        });
    }
    for (auto& thread : threads) thread.join();
    Expect(stale.load() == 0u, "a covered submission's writes were consumed before it goes on");
    Expect(consumes.load() <= Rounds * Lanes, "no submission consumes twice");
}

struct Notice {
    const PageTable* table = nullptr;
    std::vector<std::uint64_t> pages;
    unsigned calls = 0;
    bool allDirty = true;
};

void testPageTableAnnouncesBeforeItCleans() {
    PageTable table;
    constexpr std::uint64_t Pages = 8u;
    table.Reserve(Base, Pages * PageBytes);
    static_cast<void>(table.MakeResident(Base, Pages * PageBytes));
    Notice notice{&table, {}, 0u, true};
    const TakeNotice taking{&notice, [](void* context, std::span<const std::uint64_t> pages) {
                                auto& seen = *static_cast<Notice*>(context);
                                ++seen.calls;
                                seen.pages.assign(pages.begin(), pages.end());
                                for (const auto page : pages) seen.allDirty = seen.allDirty && seen.table->StateOf(page * PageBytes) == PageState::CpuDirty;
                            }};
    const auto first = Base / PageBytes;
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes, {}, taking));
    Expect(notice.calls == 1u && notice.pages.size() == Pages && notice.allDirty, "every dirty page is announced while it is still dirty");
    static_cast<void>(table.ConsumeDirty(changes, {}, taking));
    Expect(notice.calls == 1u, "a consume that takes nothing announces nothing");
    table.AdvanceFrame();
    for (unsigned step = 0; step < PageTable::BusyAfterWrites; ++step) {
        table.AdvanceFrame();
        Expect(table.HandleWrite(Base, changes), "a write reaches the page that turns busy");
        static_cast<void>(table.ConsumeDirty(changes, {}, taking));
    }
    Expect(table.HasBusyIn(Base, PageBytes), "the page written every frame is busy");
    table.AdvanceFrame();
    const PageTable::WriteCheck changed = [](std::uint64_t, bool) { return true; };
    static_cast<void>(table.ConsumeDirty(changes, changed, taking));
    Expect(notice.pages == std::vector<std::uint64_t>{first}, "a frame's first consume announces the busy pages it hashes");
    Expect(table.HandleWrite(Base + 3u * PageBytes, changes), "a write reaches a second page");
    const auto ranges = table.ConsumeDirty(changes, changed, taking);
    if (table.BusyHashDue()) {
        Expect(notice.pages.size() == 2u, "a consume that hashes busy pages announces them");
    } else {
        Expect(notice.pages == std::vector<std::uint64_t>{first + 3u}, "a busy page left for the next frame is not announced");
        Expect(ranges == std::vector<DirtyRange>{{Base + 3u * PageBytes, PageBytes}}, "a busy page left for the next frame is not returned");
    }
}

}

int main() {
    Waits::SetEnabled(true);
    testOnlyOverlappingRangesWait();
    testLaterAnnouncementsAdd();
    testFullWaits();
    testOwnScopeDoesNotWait();
    testMorePublishesThanSlots();
    testCleanedPagesAreQueuedAfterTheWait();
    testTicketsShareAConsume();
    testCoveredSubmissionsSeeTheirWrites();
    testPageTableAnnouncesBeforeItCleans();
    if (failures != 0) return 1;
    std::printf("agc_unified_consume_publishes_tests passed\n");
    return 0;
}
