#include "AllocationCounter.hpp"
#include <atomic>
#include <new>

extern "C" void* __real__Znwy(std::size_t bytes);

namespace {

std::atomic<int> countingThreads{0};
thread_local bool countingAllocations = false;
thread_local std::size_t countedAllocations = 0;

}

extern "C" void BeginAllocationCount_nid_no_patch() noexcept {
    countedAllocations = 0;
    countingAllocations = true;
    countingThreads.fetch_add(1, std::memory_order_relaxed);
}

extern "C" std::size_t EndAllocationCount_nid_no_patch() noexcept {
    countingAllocations = false;
    countingThreads.fetch_sub(1, std::memory_order_relaxed);
    return countedAllocations;
}

extern "C" void AllocateForCount_nid_no_patch(std::size_t bytes) {
    void* (*volatile allocate)(std::size_t) = &::operator new;
    void* allocation = allocate(bytes);
    ::operator delete(allocation);
}

extern "C" void* __wrap__Znwy(std::size_t bytes) {
    if (countingThreads.load(std::memory_order_relaxed) != 0 && countingAllocations) ++countedAllocations;
    return __real__Znwy(bytes);
}
