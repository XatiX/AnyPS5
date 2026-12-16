#include "prx/libc/include/StoryWait.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

namespace {

constexpr std::size_t SlotCount = 256;
constexpr int Depth = 4;
constexpr std::size_t TopCount = 4;
constexpr std::size_t RingCount = 16;
constexpr std::size_t ErrorCount = 64;
constexpr std::size_t WaitLines = 12;
constexpr std::size_t CallLines = 3;
constexpr std::size_t ErrorLines = 4;

struct Waiting {
    const char* fn;
    const void* object;
    char objectName[32];
    std::uint64_t since;
};

struct Total {
    const char* fn;
    const void* object;
    std::uint64_t ns;
    std::uint32_t count;
};

struct CpuClock {
#ifdef _WIN32
    HANDLE thread = nullptr;
#else
    clockid_t clock = 0;
    bool valid = false;
#endif
};

struct Slot {
    std::atomic<bool> used{false};
    std::atomic_flag busy = ATOMIC_FLAG_INIT;
    std::uint64_t tid = 0;
    char name[32]{};
    bool main = false;
    CpuClock cpu;
    std::uint64_t cpuNs = 0;
    Waiting stack[Depth]{};
    int depth = 0;
    Total totals[TopCount]{};
    const char* ring[RingCount]{};
    std::uint32_t ringAt = 0;
};

struct Error {
    const char* fn;
    std::int32_t code;
    std::uint64_t count;
};

struct State {
    Slot slots[SlotCount];
    std::atomic<std::uint64_t> windowStart{0};
    std::atomic<std::uint64_t> opens{0}, failedOpens{0}, reads{0}, bytes{0};
    std::mutex filesMutex;
    char lastPath[96]{};
    std::mutex errorsMutex;
    Error errors[ErrorCount]{};
};

// Never destroyed: guest threads may still report while the process exits.
State& state() {
    static State* value = new State;
    return *value;
}

std::uint64_t nowNs() {
    static const auto start = std::chrono::steady_clock::now();
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
}

[[maybe_unused]] const std::uint64_t processStart = nowNs();

std::uint64_t threadId() {
#ifdef _WIN32
    return GetCurrentThreadId();
#elif defined(__linux__)
    return static_cast<std::uint64_t>(::syscall(SYS_gettid));
#else
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pthread_self()));
#endif
}

// libc is loaded by the thread that runs the title's main, before any other thread exists.
const std::uint64_t initialThread = threadId();

CpuClock openCpuClock() {
    CpuClock result;
#ifdef _WIN32
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &result.thread, THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0)) result.thread = nullptr;
#elif defined(__linux__)
    result.valid = pthread_getcpuclockid(pthread_self(), &result.clock) == 0;
#endif
    return result;
}

std::uint64_t threadCpuNs(const CpuClock& cpu) {
#ifdef _WIN32
    FILETIME creation, exit, kernel, user;
    if (cpu.thread == nullptr || !GetThreadTimes(cpu.thread, &creation, &exit, &kernel, &user)) return 0;
    const auto value = [](const FILETIME& time) { return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32u) | time.dwLowDateTime; };
    return (value(kernel) + value(user)) * 100u;
#else
    timespec time{};
    if (!cpu.valid || clock_gettime(cpu.clock, &time) != 0) return 0;
    return static_cast<std::uint64_t>(time.tv_sec) * 1000000000u + static_cast<std::uint64_t>(time.tv_nsec);
#endif
}

void closeCpuClock(CpuClock& cpu) {
#ifdef _WIN32
    if (cpu.thread != nullptr) CloseHandle(cpu.thread);
#endif
    cpu = {};
}

// Bounded: a guest signal handler can re-enter on the thread that already holds the slot, and a
// record lost then is better than a guest thread that never runs again.
class Hold {
public:
    explicit Hold(Slot& slot) : slot(slot) {
        for (int attempt = 0; attempt < 100000; ++attempt) {
            if (!slot.busy.test_and_set(std::memory_order_acquire)) {
                held = true;
                return;
            }
        }
    }
    ~Hold() {
        if (held) slot.busy.clear(std::memory_order_release);
    }
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;
    explicit operator bool() const { return held; }

private:
    Slot& slot;
    bool held = false;
};

// Guest names go into a quoted field of a one-line record.
template <std::size_t N>
void copyText(char (&out)[N], const char* text) {
    std::size_t length = 0;
    for (; text != nullptr && text[length] != '\0' && length + 1 < N; ++length) {
        const auto c = static_cast<unsigned char>(text[length]);
        out[length] = (c < 0x20 || c == 0x7f || c == '"') ? '?' : static_cast<char>(c);
    }
    out[length] = '\0';
}

thread_local int ownSlot = -1;

Slot* own() {
    if (ownSlot >= 0) return &state().slots[ownSlot];
    if (ownSlot == -2) return nullptr;
    for (std::size_t index = 0; index < SlotCount; ++index) {
        Slot& slot = state().slots[index];
        bool expected = false;
        if (!slot.used.compare_exchange_strong(expected, true)) continue;
        Hold hold(slot);
        slot.tid = threadId();
        slot.main = slot.tid == initialThread;
        copyText(slot.name, slot.main ? "main" : "");
        slot.cpu = openCpuClock();
        slot.cpuNs = threadCpuNs(slot.cpu);
        slot.depth = 0;
        std::memset(slot.totals, 0, sizeof(slot.totals));
        std::memset(slot.ring, 0, sizeof(slot.ring));
        slot.ringAt = 0;
        ownSlot = static_cast<int>(index);
        return &slot;
    }
    ownSlot = -2;
    return nullptr;
}

void remember(Slot& slot, const char* fn) {
    if (slot.ring[(slot.ringAt + RingCount - 1) % RingCount] == fn) return;
    slot.ring[slot.ringAt++ % RingCount] = fn;
}

void addTotal(Slot& slot, const char* fn, const void* object, std::uint64_t ns) {
    Total* smallest = &slot.totals[0];
    for (Total& total : slot.totals) {
        if (total.fn == fn && total.object == object) {
            total.ns += ns;
            ++total.count;
            return;
        }
        if (total.ns < smallest->ns || total.fn == nullptr) smallest = &total;
        if (total.fn == nullptr) break;
    }
    *smallest = {fn, object, smallest->ns + ns, 1};
}

// ETIMEDOUT, EAGAIN and EBUSY answer a poll or a timed wait; they are listed but not counted as errors.
bool expectedError(std::int32_t code) {
    const auto value = static_cast<std::uint32_t>(code);
    return value == 0x8002003cu || value == 0x80020023u || value == 0x80020010u;
}

struct Text {
    char* out;
    std::size_t capacity;
    std::size_t length = 0;

    void add(const char* format, ...) __attribute__((format(printf, 2, 3))) {
        if (length + 1 >= capacity) return;
        va_list arguments;
        va_start(arguments, format);
        const int written = std::vsnprintf(out + length, capacity - length, format, arguments);
        va_end(arguments);
        if (written > 0) length = std::min(length + static_cast<std::size_t>(written), capacity - 1);
    }
};

struct Row {
    std::uint64_t tid;
    char name[32];
    bool main;
    Waiting now;
    bool waiting;
    std::uint32_t cpuPercent;
    Total top;
    const char* calls[RingCount];
    std::uint32_t alike;
    bool folded;
};

// "PoolThread 7" and "PoolThread 12" in the same call are one line: pools would otherwise push the
// render and game threads out of the report.
std::size_t stemLength(const char* name) {
    std::size_t length = std::strlen(name);
    while (length != 0 && (name[length - 1] == ' ' || (name[length - 1] >= '0' && name[length - 1] <= '9'))) --length;
    return length;
}

bool sameGroup(const Row& a, const Row& b) {
    if (a.main || b.main || a.waiting != b.waiting) return false;
    if (a.waiting && std::strcmp(a.now.fn, b.now.fn) != 0) return false;
    const auto length = stemLength(a.name);
    return length != 0 && length == stemLength(b.name) && std::memcmp(a.name, b.name, length) == 0;
}

}  // namespace

extern "C" double StoryEvery_nid_no_patch() noexcept {
    static const double every = [] {
        const char* value = std::getenv("APS5_STORY_EVERY");
        const double seconds = value != nullptr ? std::atof(value) : 0.0;
        return seconds >= 1.0 ? seconds : 10.0;
    }();
    return every;
}

extern "C" double StorySeconds_nid_no_patch() noexcept {
    return static_cast<double>(nowNs()) / 1e9;
}

extern "C" void StoryThread_nid_no_patch(const char* name, bool main) noexcept {
    if (!StoryOn()) return;
    Slot* slot = own();
    if (slot == nullptr) return;
    Hold hold(*slot);
    if (!hold) return;
    if (main) slot->main = true;
    if (name != nullptr && name[0] != '\0') copyText(slot->name, name);
}

extern "C" void StoryThreadNamed_nid_no_patch(std::uint64_t tid, const char* name) noexcept {
    if (!StoryOn()) return;
    for (Slot& slot : state().slots) {
        if (!slot.used.load()) continue;
        Hold hold(slot);
        if (hold && slot.tid == tid) copyText(slot.name, name);
    }
}

extern "C" void StoryThreadExit_nid_no_patch() noexcept {
    if (ownSlot < 0) return;
    Slot& slot = state().slots[ownSlot];
    {
        Hold hold(slot);
        closeCpuClock(slot.cpu);
    }
    slot.used.store(false);
    ownSlot = -1;
}

extern "C" int StoryWaitEnter_nid_no_patch(const char* fn, const void* object, const char* objectName) noexcept {
    if (!StoryOn()) return -1;
    Slot* slot = own();
    if (slot == nullptr) return -1;
    Hold hold(*slot);
    if (!hold || slot->depth >= Depth) return -1;
    const int token = slot->depth++;
    Waiting& waiting = slot->stack[token];
    waiting.fn = fn;
    waiting.object = object;
    copyText(waiting.objectName, objectName);
    waiting.since = nowNs();
    remember(*slot, fn);
    return token;
}

// Leaving sets the depth back to the token, so a wait skipped by a longjmp is dropped with it.
extern "C" void StoryWaitLeave_nid_no_patch(int token) noexcept {
    if (token < 0 || ownSlot < 0) return;
    Slot& slot = state().slots[ownSlot];
    Hold hold(slot);
    if (!hold || token >= slot.depth) return;
    const Waiting& waiting = slot.stack[token];
    const auto now = nowNs();
    const auto from = std::max(waiting.since, state().windowStart.load(std::memory_order_relaxed));
    addTotal(slot, waiting.fn, waiting.object, now > from ? now - from : 0);
    slot.depth = token;
}

extern "C" void StoryCall_nid_no_patch(const char* fn) noexcept {
    if (!StoryOn()) return;
    Slot* slot = own();
    if (slot == nullptr) return;
    Hold hold(*slot);
    if (hold) remember(*slot, fn);
}

extern "C" void StoryFileOpen_nid_no_patch(const char* fn, const char* path, bool failed) noexcept {
    if (!StoryOn()) return;
    StoryCall_nid_no_patch(fn);
    State& all = state();
    (failed ? all.failedOpens : all.opens).fetch_add(1, std::memory_order_relaxed);
    std::unique_lock lock(all.filesMutex, std::try_to_lock);
    if (lock.owns_lock() && !failed) copyText(all.lastPath, path);
}

extern "C" void StoryFileRead_nid_no_patch(const char* fn, std::uint64_t bytes) noexcept {
    if (!StoryOn()) return;
    StoryCall_nid_no_patch(fn);
    state().reads.fetch_add(1, std::memory_order_relaxed);
    state().bytes.fetch_add(bytes, std::memory_order_relaxed);
}

extern "C" void StoryError_nid_no_patch(const char* fn, std::int32_t code) noexcept {
    if (!StoryOn()) return;
    StoryCall_nid_no_patch(fn);
    State& all = state();
    std::unique_lock lock(all.errorsMutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    for (Error& error : all.errors) {
        if (error.fn != nullptr && (error.fn != fn || error.code != code)) continue;
        error = {fn, code, error.count + 1};
        return;
    }
}

extern "C" std::size_t StoryWaitReport_nid_no_patch(char* out, std::size_t capacity, WaitStory* snapshot) noexcept {
    if (capacity != 0) out[0] = '\0';
    if (snapshot != nullptr) *snapshot = {};
    if (!StoryOn()) return 0;
    State& all = state();
    static std::mutex reportMutex;
    std::lock_guard report(reportMutex);
    static Row rows[SlotCount];
    std::size_t count = 0;
    const auto now = nowNs();
    const auto windowStart = all.windowStart.exchange(now);
    const auto window = std::max<std::uint64_t>(now - windowStart, 1);
    for (Slot& slot : all.slots) {
        if (!slot.used.load()) continue;
        Hold hold(slot);
        if (!hold) continue;
        Row& row = rows[count++];
        row = {};
        row.tid = slot.tid;
        std::memcpy(row.name, slot.name, sizeof(row.name));
        row.main = slot.main;
        row.waiting = slot.depth > 0;
        if (row.waiting) {
            row.now = slot.stack[slot.depth - 1];
            const auto from = std::max(row.now.since, windowStart);
            addTotal(slot, row.now.fn, row.now.object, now > from ? now - from : 0);
        }
        const auto cpu = threadCpuNs(slot.cpu);
        row.cpuPercent = cpu > slot.cpuNs ? static_cast<std::uint32_t>(std::min<std::uint64_t>((cpu - slot.cpuNs) * 100 / window, 100)) : 0;
        slot.cpuNs = cpu;
        for (const Total& total : slot.totals) {
            if (total.fn != nullptr && total.ns >= row.top.ns) row.top = total;
        }
        std::memset(slot.totals, 0, sizeof(slot.totals));
        for (std::size_t back = 0; back < RingCount; ++back) row.calls[back] = slot.ring[(slot.ringAt + back) % RingCount];
    }
    for (std::size_t index = 0; index < count; ++index) {
        Row& row = rows[index];
        if (row.folded) continue;
        row.alike = 1;
        for (std::size_t other = index + 1; other < count; ++other) {
            if (rows[other].folded || !sameGroup(row, rows[other])) continue;
            rows[other].folded = true;
            ++row.alike;
            row.cpuPercent = std::max(row.cpuPercent, rows[other].cpuPercent);
        }
    }
    count = static_cast<std::size_t>(std::remove_if(rows, rows + count, [](const Row& row) { return row.folded; }) - rows);
    // Main first, then whoever uses the CPU, then single threads before pools, longest wait first.
    std::sort(rows, rows + count, [](const Row& a, const Row& b) {
        if (a.main != b.main) return a.main;
        if (a.cpuPercent != b.cpuPercent) return a.cpuPercent > b.cpuPercent;
        if ((a.alike > 1) != (b.alike > 1)) return a.alike == 1;
        if (a.waiting != b.waiting) return a.waiting;
        return a.waiting && a.now.since < b.now.since;
    });

    Text text{out, capacity};
    const double t = static_cast<double>(now) / 1e9;
    for (std::size_t index = 0; index < std::min(count, WaitLines); ++index) {
        const Row& row = rows[index];
        const double seconds = row.waiting ? static_cast<double>(now - row.now.since) / 1e9 : 0.0;
        text.add("[story] wait t=%.1f tid=0x%llx thread=\"%s\" now=%s obj=0x%llx name=\"%s\" for=%.1f cpu=%u", t,
                 static_cast<unsigned long long>(row.tid), row.name, row.waiting ? row.now.fn : "running",
                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(row.waiting ? row.now.object : nullptr)),
                 row.waiting ? row.now.objectName : "", seconds, row.cpuPercent);
        if (row.top.fn != nullptr) text.add(" top=%s:%.1f/%u", row.top.fn, static_cast<double>(row.top.ns) / 1e9, row.top.count);
        if (row.alike > 1) text.add(" n=%u", row.alike);
        text.add("\n");
    }
    for (std::size_t index = 0; index < std::min(count, CallLines); ++index) {
        const Row& row = rows[index];
        text.add("[story] call t=%.1f tid=0x%llx last=", t, static_cast<unsigned long long>(row.tid));
        const char* separator = "";
        for (const char* fn : row.calls) {
            if (fn == nullptr) continue;
            text.add("%s%s", separator, fn);
            separator = ",";
        }
        text.add("\n");
    }

    const auto opens = all.opens.exchange(0);
    const auto failed = all.failedOpens.exchange(0);
    const auto reads = all.reads.exchange(0);
    const auto bytes = all.bytes.exchange(0);
    {
        std::lock_guard lock(all.filesMutex);
        text.add("[story] file t=%.1f opens=%llu failed=%llu reads=%llu bytes=%llu last=\"%s\"\n", t,
                 static_cast<unsigned long long>(opens), static_cast<unsigned long long>(failed),
                 static_cast<unsigned long long>(reads), static_cast<unsigned long long>(bytes), all.lastPath);
    }

    Error errors[ErrorCount];
    {
        std::lock_guard lock(all.errorsMutex);
        std::memcpy(errors, all.errors, sizeof(errors));
        std::memset(all.errors, 0, sizeof(all.errors));
    }
    std::sort(errors, errors + ErrorCount, [](const Error& a, const Error& b) { return a.count > b.count; });
    for (std::size_t index = 0; index < ErrorLines && errors[index].count != 0; ++index) {
        text.add("[story] error t=%.1f fn=%s code=0x%08x count=%llu\n", t, errors[index].fn,
                 static_cast<unsigned>(errors[index].code), static_cast<unsigned long long>(errors[index].count));
    }

    if (snapshot != nullptr) {
        snapshot->threadCount = static_cast<std::uint32_t>(std::min<std::size_t>(count, 4));
        for (std::uint32_t index = 0; index < snapshot->threadCount; ++index) {
            const Row& row = rows[index];
            auto& thread = snapshot->threads[index];
            std::memcpy(thread.name, row.name, sizeof(thread.name));
            thread.fn = row.waiting ? row.now.fn : "running";
            std::memcpy(thread.object, row.waiting ? row.now.objectName : "", row.waiting ? sizeof(thread.object) : 1);
            thread.seconds = row.waiting ? static_cast<double>(now - row.now.since) / 1e9 : 0.0;
            thread.cpuPercent = row.cpuPercent;
            thread.main = row.main;
        }
        snapshot->opens = opens;
        snapshot->readBytes = bytes;
        for (const Error& error : errors) {
            if (error.count == 0 || expectedError(error.code)) continue;
            if (snapshot->topErrorFn == nullptr) {
                snapshot->topErrorFn = error.fn;
                snapshot->topErrorCode = error.code;
            }
            snapshot->errors += error.count;
        }
    }
    return text.length;
}
