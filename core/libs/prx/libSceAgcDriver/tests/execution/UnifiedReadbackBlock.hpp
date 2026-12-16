#pragma once

#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include <cstring>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {
using AgcDriver::Graphics::Require;

class GuestBlock {
public:
    explicit GuestBlock(std::size_t bytes) : size(bytes) {
#ifdef _WIN32
        block = static_cast<std::uint8_t*>(GuestArena::GuestArenaAllocate_nid_postfix(size, size));
        if (block != nullptr) GuestArena::GuestArenaCommit_nid_postfix(block, size, PAGE_READWRITE, size);
#else
        constexpr std::uintptr_t FirstHint = std::uintptr_t{2} << 32u;
        constexpr std::uintptr_t Limit = std::uintptr_t{1} << 40u;
        for (std::uintptr_t hint = FirstHint; block == nullptr && hint < Limit; hint += std::uintptr_t{1} << 32u) {
            void* mapped = mmap(reinterpret_cast<void*>(hint), size,
                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (mapped != MAP_FAILED) block = static_cast<std::uint8_t*>(mapped);
        }
#endif
        Require(block != nullptr, "mirror readback: cannot allocate a guest block within the mirror window");
        std::memset(block, 0, size);
        GuestAllocations::Mutation().Add(block, size, true, true, true);
    }

    ~GuestBlock() {
        GuestAllocations::Mutation().Remove(block);
#ifdef _WIN32
        GuestArena::GuestArenaReset_nid_postfix(block, size);
        GuestArena::GuestArenaRelease_nid_postfix(block, size);
#else
        munmap(block, size);
#endif
    }

    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    std::uint8_t* Data() const { return block; }
    std::uint64_t Address() const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block)); }

private:
    std::uint8_t* block = nullptr;
    std::size_t size;
};

}
