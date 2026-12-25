#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderMemory.hpp"
#include "Optimization/SrtWalker.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>

namespace AgcDriver {

struct ShaderMemoryReadTest {
    static bool Fetch(ShaderMemory& memory, std::uint64_t address, std::span<std::uint32_t> words) {
        if (words.size() == 1) return ShaderMemory::read(&memory, address, words.data());
        return ShaderMemory::readWords(&memory, address, words.data(), words.size());
    }
    static ShaderRecompiler::SrtWriteStamp Stamp(ShaderMemory& memory, std::uint64_t address, std::uint64_t bytes) { return ShaderMemory::stampWrites(&memory, address, bytes); }
};

}

using AgcDriver::ShaderMemory;
using AgcDriver::ShaderMemoryReadTest;

namespace {

constexpr std::size_t PageWords = 1024;
constexpr std::size_t PageBytes = PageWords * sizeof(std::uint32_t);

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

alignas(PageBytes) std::array<std::uint32_t, 2 * PageWords> guest{};

struct Known {
    std::array<std::uint32_t, 2 * PageWords> words{};
    std::uint64_t bytes = sizeof(guest);
    std::uint64_t version = 0;
    std::uint32_t reads = 0;
    std::uint32_t flushes = 0;
    bool held = true;
};

Known known;

std::uint64_t base() {
    return reinterpret_cast<std::uintptr_t>(guest.data());
}

constexpr ShaderMemory::KnownMemory Hooks{
    [](std::uint64_t address, std::uint64_t bytes) { return known.held && address < base() + known.bytes && address + bytes > base(); },
    [](std::uint64_t address, std::span<std::byte> out) {
        if (!known.held || address < base() || address + out.size() > base() + known.bytes) return false;
        ++known.reads;
        std::memcpy(out.data(), reinterpret_cast<const std::byte*>(known.words.data()) + (address - base()), out.size());
        return true;
    },
    [](std::uint64_t address, std::uint64_t bytes) { return known.held && address >= base() && address + bytes <= base() + known.bytes ? known.version : 0u; },
};

void start() {
    known = Known{};
    known.version = 5;
    for (std::size_t word = 0; word < guest.size(); ++word) {
        known.words[word] = 0x10000u + static_cast<std::uint32_t>(word);
        guest[word] = 0x20000u + static_cast<std::uint32_t>(word);
    }
}

void testKnownPageIsNotFlushed() {
    start();
    ShaderMemory memory({});
    std::array<std::uint32_t, PageWords> words{};
    Expect(ShaderMemoryReadTest::Fetch(memory, base(), words) && std::equal(words.begin(), words.end(), known.words.begin()), "a page held whole is read from the held table");
    std::uint32_t word = 0;
    Expect(ShaderMemoryReadTest::Fetch(memory, base() + PageBytes + 40u, std::span(&word, 1)) && word == known.words[PageWords + 10u], "a single word is too");
    Expect(known.flushes == 0u, "neither page waits for GPU writes");
}

void testLostTableFlushesBeforeReading() {
    start();
    ShaderMemory memory({});
    std::array<std::uint32_t, 32> words{};
    Expect(ShaderMemoryReadTest::Fetch(memory, base(), words) && known.flushes == 0u, "the first blocks come from the held table");
    known.held = false;
    Expect(ShaderMemoryReadTest::Fetch(memory, base() + 64u * sizeof(std::uint32_t), words) && known.flushes == 1u, "a table dropped since then flushes the page first");
    Expect(words.front() == 0x30000u + 64u, "the words read are the ones the flush landed");
    std::uint32_t word = 0;
    Expect(ShaderMemoryReadTest::Fetch(memory, base() + 200u * sizeof(std::uint32_t), std::span(&word, 1)) && word == 0x30000u + 200u && known.flushes == 1u, "one flush serves the page");
}

void testPartlyHeldPageIsFlushed() {
    start();
    known.bytes = PageBytes / 2u;
    ShaderMemory memory({});
    std::array<std::uint32_t, PageWords> words{};
    Expect(ShaderMemoryReadTest::Fetch(memory, base(), words) && known.flushes == 1u, "a page the table covers in part is flushed at once");
}

void testStampSkipsPagesOfItsVersion() {
    start();
    ShaderMemory memory({});
    std::array<std::uint32_t, 2 * PageWords> words{};
    Expect(ShaderMemoryReadTest::Fetch(memory, base(), words), "both pages are read");
    auto before = known.reads;
    Expect(ShaderMemoryReadTest::Stamp(memory, base(), sizeof(guest)).generation == 5u && known.reads == before, "pages of the current version vouch without being compared");
    known.version = 6;
    before = known.reads;
    Expect(ShaderMemoryReadTest::Stamp(memory, base(), sizeof(guest)).generation == 6u && known.reads != before, "pages of an older version are compared");
    known.version = 7;
    known.words[PageWords + 3u]++;
    Expect(ShaderMemoryReadTest::Stamp(memory, base(), sizeof(guest)).generation == 0u, "a changed word refuses the stamp");
}

void testMixedVersionsAreCompared() {
    start();
    ShaderMemory memory({});
    std::array<std::uint32_t, 16> words{};
    Expect(ShaderMemoryReadTest::Fetch(memory, base(), words), "the first block is read");
    known.words[0]++;
    known.version = 6;
    Expect(ShaderMemoryReadTest::Fetch(memory, base() + sizeof(words), words), "the second block is read from a later version");
    Expect(ShaderMemoryReadTest::Stamp(memory, base(), PageBytes).generation == 0u, "a page read across two versions does not vouch for the later one");
}

}

int main() {
    ShaderMemory::SetKnownMemory(&Hooks);
    AgcDriver::GuestMemory::SetFlushHook([](std::uint64_t address, std::size_t bytes) {
        if (address >= base() + sizeof(guest) || address + bytes <= base()) return;
        ++known.flushes;
        for (std::size_t word = 0; word < guest.size(); ++word) guest[word] = 0x30000u + static_cast<std::uint32_t>(word);
    });
    testKnownPageIsNotFlushed();
    testLostTableFlushesBeforeReading();
    testPartlyHeldPageIsFlushed();
    testStampSkipsPagesOfItsVersion();
    testMixedVersionsAreCompared();
    AgcDriver::GuestMemory::SetFlushHook(nullptr);
    ShaderMemory::SetKnownMemory(nullptr);
    if (failures == 0) std::puts("unified known pages: ok");
    return failures == 0 ? 0 : 1;
}
