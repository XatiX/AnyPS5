#include "prx/libc/include/specifics/linux/ProtectionOwner.hpp"
#include <atomic>
#include <cstdio>
#include <pthread.h>
#include <cstdlib>
#include <string>

namespace {

constexpr std::size_t PageBytes = 4096;

void Require(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "linux protection owner: %s\n", message);
    std::exit(1);
}

std::string Access(const std::byte* page) {
    const auto mapping = HostMapping::Find(reinterpret_cast<std::uintptr_t>(page), "linux protection owner test");
    Require(mapping.has_value(), "the page is not mapped");
    return std::string{mapping->readable ? 'r' : '-', mapping->writable ? 'w' : '-'};
}

}

struct LiveStack {
    std::atomic<bool> running{false};
    std::atomic<bool> armed{false};
};

void* RunOnStack(void* opaque) {
    auto& state = *static_cast<LiveStack*>(opaque);
    state.running.store(true);
    while (!state.armed.load()) {}
    volatile std::byte frame[2 * PageBytes];
    for (std::size_t at = 0; at < sizeof(frame); at += 64) frame[at] = std::byte{1};
    return nullptr;
}

void ArmAroundLiveStack() {
    constexpr std::size_t StackBytes = 64 * PageBytes;
    void* const mapped = ::mmap(nullptr, StackBytes + PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Require(mapped != MAP_FAILED, "mmap failed");
    const auto base = reinterpret_cast<std::uintptr_t>(mapped);
    ProtectionOwner owner;
    bool held = false;
    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapReadOnly, &held), "arming failed");
    owner.NoteStack(base, StackBytes);
    Require(Access(static_cast<std::byte*>(mapped)) == "rw", "a cap from an earlier use stayed under a stack");

    LiveStack state;
    pthread_attr_t attributes;
    pthread_t thread;
    Require(pthread_attr_init(&attributes) == 0 && pthread_attr_setstack(&attributes, mapped, StackBytes) == 0, "stack attributes failed");
    Require(pthread_create(&thread, &attributes, RunOnStack, &state) == 0, "pthread_create failed");
    while (!state.running.load()) {}
    Require(owner.TrackProtect(base, StackBytes + PageBytes, ProtectionOwner::CapReadOnly, &held) && held, "an arm over a live stack was not reported");
    state.armed.store(true);
    Require(pthread_join(thread, nullptr) == 0, "pthread_join failed");
    pthread_attr_destroy(&attributes);
    Require(Access(static_cast<std::byte*>(mapped) + StackBytes) == "r-", "the page next to the stack was not armed");

    std::uintptr_t begin = 0;
    std::uintptr_t end = 0;
    Require(owner.StackIn(base - PageBytes, 2 * PageBytes, begin, end) && begin == base && end == base + StackBytes, "a noted stack was not found");
    Require(!owner.StackIn(base + StackBytes, PageBytes, begin, end), "a range past the stack was reported as stack");
    owner.ForgetStack(base, StackBytes);
    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapReadOnly, &held) && !held, "a released stack could not be armed");
    owner.Forget(base, StackBytes + PageBytes);
    ::mprotect(mapped, StackBytes + PageBytes, PROT_READ | PROT_WRITE);
    Require(::munmap(mapped, StackBytes + PageBytes) == 0, "munmap failed");
}

void NestedStacks() {
    constexpr std::size_t Bytes = 8 * PageBytes;
    void* const mapped = ::mmap(nullptr, Bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Require(mapped != MAP_FAILED, "mmap failed");
    auto* const pages = static_cast<std::byte*>(mapped);
    const auto base = reinterpret_cast<std::uintptr_t>(mapped);
    ProtectionOwner owner;
    bool held = false;
    owner.NoteStack(base, Bytes);
    owner.NoteStack(base + PageBytes + 16, PageBytes);
    Require(owner.TrackProtect(base + 4 * PageBytes, PageBytes, ProtectionOwner::CapReadOnly, &held) && held && Access(pages + 4 * PageBytes) == "rw", "a stack above an inner stack was armed");
    owner.NoteStack(base, PageBytes);
    owner.ForgetStack(base, PageBytes);
    owner.ForgetStack(base + PageBytes + 16, PageBytes);
    Require(owner.TrackProtect(base, Bytes, ProtectionOwner::CapReadOnly, &held) && held && Access(pages) == "rw" && Access(pages + 7 * PageBytes) == "rw", "forgetting an inner stack dropped the outer one");
    std::uintptr_t begin = 0;
    std::uintptr_t end = 0;
    Require(owner.StackIn(base + 5 * PageBytes, PageBytes, begin, end) && begin <= base + 5 * PageBytes && end == base + Bytes, "the outer stack was not found");
    owner.ForgetStack(base, Bytes);
    Require(!owner.StackIn(base, Bytes, begin, end), "a forgotten stack was still found");
    Require(owner.TrackProtect(base, Bytes, ProtectionOwner::CapReadOnly, &held) && !held, "a released stack could not be armed");

    const auto lifted = owner.NoteStack(base + 2 * PageBytes, 3 * PageBytes);
    Require(lifted.size() == 1 && lifted[0].first == base + 2 * PageBytes && lifted[0].second == base + 5 * PageBytes, "the lifted caps were not reported");
    owner.ForgetStack(base + 2 * PageBytes, 3 * PageBytes);
    owner.Forget(base, Bytes);
    Require(::munmap(mapped, Bytes) == 0, "munmap failed");
}

int main() {
    void* const mapped = ::mmap(nullptr, 3 * PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Require(mapped != MAP_FAILED, "mmap failed");
    auto* const pages = static_cast<std::byte*>(mapped);
    const auto base = reinterpret_cast<std::uintptr_t>(pages);
    Require(::mprotect(pages + PageBytes, PageBytes, PROT_READ) == 0, "mprotect failed");

    ProtectionOwner owner;
    bool held = false;
    Require(owner.TrackProtect(base, 3 * PageBytes, ProtectionOwner::CapNoAccess, &held) && !held, "arming failed");
    Require(Access(pages) == "--" && Access(pages + PageBytes) == "--", "a no-access cap left a page open");
    Require(owner.TrackProtect(base, 3 * PageBytes, ProtectionOwner::CapNone, &held) && held, "disarming did not report the guest's read-only page");
    Require(Access(pages) == "rw" && Access(pages + PageBytes) == "r-" && Access(pages + 2 * PageBytes) == "rw", "disarming did not restore the guest protection");

    owner.Pin(base, PageBytes);
    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapReadOnly, &held) && held, "an arm over a pinned page was not reported");
    Require(Access(pages) == "rw", "a pinned page lost write access");
    Require(owner.Unpin(base, PageBytes), "the refused arm was not reported at unpin");

    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapReadOnly, &held), "arming failed after unpin");
    Require(Access(pages) == "r-", "the cap was not applied after unpin");
    owner.Pin(base + 16, 8);
    Require(Access(pages) == "r-", "pinning opened a clean page before preparation");
    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapNone, &held) && !held && Access(pages) == "rw", "the prepare hook could not lift a read-only cap");
    Require(!owner.Unpin(base + 16, 8), "an unpin reported an arm that was not refused");

    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapReadOnly, &held), "arming failed");
    const auto change = [&] { return ::mprotect(pages, PageBytes, PROT_READ | PROT_WRITE) == 0 ? 0 : 1; };
    Require(owner.GuestProtect(base, PageBytes, PROT_READ | PROT_WRITE, change) == 0, "mprotect failed");
    Require(Access(pages) == "r-", "a guest protection change dropped the cap");

    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapNoAccess, &held), "arming failed");
    owner.Pin(base, PageBytes);
    Require(Access(pages) == "--", "pinning opened a page before its readback");
    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapNone, &held) && !held, "the hook could not open a pinned page");
    Require(Access(pages) == "rw", "a pinned page stayed closed after its readback");
    Require(!owner.Unpin(base, PageBytes), "an unpin reported an arm that was not refused");

    std::uintptr_t end = 0;
    bool readable = false;
    bool writable = false;
    Require(!owner.Armed(base, end, readable, writable) && end == UINTPTR_MAX, "a disarmed page was reported armed");
    Require(owner.TrackProtect(base, 2 * PageBytes, ProtectionOwner::CapNoAccess, &held), "arming failed");
    Require(owner.Armed(base + 8, end, readable, writable) && readable && writable && end == base + PageBytes, "an armed page lost the guest's write access");
    Require(owner.Armed(base + PageBytes, end, readable, writable) && readable && !writable && end == base + 2 * PageBytes, "an armed read-only page was reported writable");
    Require(!owner.Armed(base - PageBytes, end, readable, writable) && end == base, "the next armed page was not reported");

    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapReadOnly, &held), "arming failed");
    const auto disarmInside = [&] {
        Require(::mprotect(pages, PageBytes, PROT_READ) == 0, "mprotect failed");
        Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapNone, &held) && held, "a disarm during a guest change did not use the new protection");
        return 0;
    };
    Require(owner.GuestProtect(base, PageBytes, PROT_READ, disarmInside) == 0 && Access(pages) == "r-", "a disarm restored the old protection");

    Require(::mprotect(pages, PageBytes, PROT_READ | PROT_WRITE) == 0, "mprotect failed");
    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapNoAccess, &held), "arming failed");
    Require(owner.Armed(base, end, readable, writable) && readable && writable, "an armed page did not answer with the guest protection");
    Require(::mprotect(pages, PageBytes, PROT_READ) == 0, "mprotect failed");
    Require(!owner.Armed(base, end, readable, writable) && end == base + PageBytes, "a remapped page kept its stale record");

    Require(::mprotect(pages, PageBytes, PROT_READ | PROT_WRITE) == 0, "mprotect failed");
    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapNoAccess, &held), "arming failed");
    owner.Forget(base, PageBytes);
    Require(!owner.Armed(base, end, readable, writable), "a forgotten page kept its record");
    const auto serial = owner.ArmSerial();
    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapNone, &held) && owner.ArmSerial() == serial, "a disarm advanced the arm serial");
    Require(owner.TrackProtect(base, PageBytes, ProtectionOwner::CapReadOnly, &held) && owner.ArmSerial() != serial, "an arm did not advance the arm serial");
    owner.Forget(base, PageBytes);
    ::mprotect(reinterpret_cast<void*>(base), PageBytes, PROT_READ | PROT_WRITE);

    Require(::munmap(mapped, 3 * PageBytes) == 0, "munmap failed");
    // The mapping disappears while a guest change is in flight.
    void* const lost = ::mmap(nullptr, PageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    Require(lost != MAP_FAILED, "mmap failed");
    const auto at = reinterpret_cast<std::uintptr_t>(lost);
    Require(owner.TrackProtect(at, PageBytes, ProtectionOwner::CapReadOnly, &held), "arming failed");
    const auto remove = [&] {
        Require(::munmap(lost, PageBytes) == 0, "munmap failed");
        return 0;
    };
    Require(owner.GuestProtect(at, PageBytes, PROT_READ | PROT_WRITE, remove) != 0, "failed cap restoration reported success");
    Require(owner.NoteStack(at, PageBytes).empty(), "failed stack lift reported success");
    owner.ForgetStack(at, PageBytes);
    owner.Forget(at, PageBytes);
    ArmAroundLiveStack();
    NestedStacks();
    return 0;
}
