# Recode GPU Core: Linux Implementation Guide

The unified recode GPU core (`core/libs/prx/libSceAgcDriver/Unified`) builds on Linux and activates the recode route by default through [RouteDefaults.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/RouteDefaults.cpp). Several host-OS primitives that back zero-copy `GpuOwned` page residency, host-imported PM4 labels, virtual-memory range queries, and syscall-safe page protection are currently implemented only under `#ifdef _WIN32` and fall back to stubs or slow paths on POSIX.

This guide catalogs every Windows-only mechanism in the recode core and its `libc` / `libkernel` memory hooks, explains the runtime impact of each current Linux fallback, and specifies what needs to be built on Linux.

## What Already Works on Linux

- **Signal-based GPU page-fault hook:** [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) installs `SIGSEGV` and `SIGBUS` handlers (`SA_SIGINFO | SA_ONSTACK | SA_RESTART`) in `GuestArenaSetGpuFaultHandler_nid_no_patch` and decodes read vs. write faults on Linux x86_64 from `uc_mcontext.gregs[REG_ERR]`.
- **Available-RAM shader build budget:** [BuildBudget.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/BuildBudget.cpp) queries free physical memory on Linux via `sysconf(_SC_AVPHYS_PAGES) * sysconf(_SC_PAGESIZE)`.
- **Basic `mprotect` and single-page readability probe:** [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) applies `PROT_NONE`, `PROT_READ`, and `PROT_READ | PROT_WRITE` with `::mprotect` and probes single pages with `process_vm_readv`.
- **Direct-memory `memfd` backing:** [DirectMemory.cpp](../../core/libs/prx/libkernel/DirectMemory/DirectMemory.cpp) already backs PS5 physical direct memory on Linux with a sealed `memfd_create` file descriptor (`PhysicalFile()`).

## Implementation Checklist

| # | Tier | Component | Primary Files | Current Linux Fallback | Primary Impact |
|---|---|---|---|---|---|
| 1 | Tier 1 | Second-view guest memory mapping (`GuestView` / `OwnStoreTarget`) | [GuestView.hpp](../../core/libs/prx/libkernel/DirectMemory/GuestView.hpp), [DirectMemory.cpp](../../core/libs/prx/libkernel/DirectMemory/DirectMemory.cpp), [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp), [GuestMemory.cpp](../../core/libs/prx/libSceAgcDriver/Execution/src/GuestMemory.cpp) | `OwnStoreTarget` returns the guest pointer itself; `MirrorHost::View` returns `nullptr` | Zero `GpuOwned` pages; ~40x slower `record` and tens of MiB/frame of synchronous GPU readbacks |
| 2 | Tier 1 | Host-imported PM4 label regions (`LabelImports`) | [LabelImports.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/LabelImports.cpp), [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) | Always sets `region.failed = true` | Every GPU label write falls back to mirror buffer stores plus post-batch CPU write-backs |
| 3 | Tier 1 | Committed/readable VMA discovery (`ReadableRanges` / `ReadableSpan`) | [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) | Assumes `[address, address + size)` is fully mapped/readable; `ReadableSpan` returns 4 KiB | Unmapped or `PROT_NONE` holes inside conservative spans are treated as open CPU memory; page-by-page VMA walks |
| 4 | Tier 1 | Batched page readability queries (`QueryReadableBatch`) | [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) | Loops calling `process_vm_readv` once per 4 KiB page | Thousands of syscalls under `MemoryCore` locks instead of batched range checks |
| 5 | Tier 2 | Protection tracking & `HostWrite` syscall pinning (`TrackProtect`) | [MemoryCore.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/MemoryCore.cpp), [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) | `MemoryCore` calls raw `mprotect` without arena coordination or `HostWrite` pins | Kernel syscalls (`read`, `pread`, `recvmsg`) into guest pages armed `PROT_READ`/`PROT_NONE` can fail with `EFAULT` |
| 6 | Tier 2 | Split `mprotect` across unmapped holes (`Protector::protect`) | [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) | Single `::mprotect` over the requested span | Returns `ENOMEM` and leaves pages unarmed when a span crosses an unmapped hole |
| 7 | Tier 2 | Main executable image guard (`gameImage` / `clipsGameImage`) | [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) | `gameImage()` returns `{0, 0}` | Wide GPU ranges near the relinked ELF can strip `PROT_EXEC` or arm `.data`/`.bss` |
| 8 | Tier 3 | Windowed `mmap` pipeline cache saves (`MappedCacheFile`) | [PipelineCache.cpp](../../core/libs/prx/libSceAgcDriver/Graphics/src/PipelineCache.cpp) | Allocates one contiguous `std::vector<std::byte>` for the full cache | Multi-hundred-MiB transient heap spikes when saving large pipeline caches |
| 9 | Tier 3 | Region kind & section-backed queries (`RegionKind` / `SectionBacked`) | [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) | Returns `"unknown"` and `false` | Degrades memory-fault diagnostics and section-backing classification |
| 10 | Tier 3 | Fault-site PC hook & symbolization (`FaultSites`) | [FaultSites.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/FaultSites.cpp), [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) | `FaultSites::Install` is compiled out; `gpuFault` omits faulting RIP | `APS5_RECODE_FAULT_SITES` reports nothing on Linux |

---

## Tier 1: Performance and Correctness Blockers

### 1. Second-View Guest Memory Mapping (`GuestView` and `OwnStoreTarget`)

**Files:**
- [GuestView.hpp](../../core/libs/prx/libkernel/DirectMemory/GuestView.hpp) and [GuestView.cpp](../../core/libs/prx/libkernel/DirectMemory/GuestView.cpp)
- [DirectMemory.cpp](../../core/libs/prx/libkernel/DirectMemory/DirectMemory.cpp) (`SharedView`, `CommitThroughView`, `PhysicalBacking`)
- [GuestArena.hpp](../../core/libs/prx/libc/include/GuestArena.hpp) and [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) (`GuestArenaSetViewResolver_nid_no_patch`, `GuestArenaViewAddress_nid_no_patch`)
- [GuestMemory.cpp](../../core/libs/prx/libSceAgcDriver/Execution/src/GuestMemory.cpp) (`OwnStoreTarget`)
- [MirrorHost.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/MirrorHost.cpp) and [MemoryCoreOwned.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/MemoryCoreOwned.cpp)

**How Windows works:**
`GuestView` reserves a contiguous, permanently `PAGE_READWRITE` virtual address range backed by the same file-mapping sections (`MapViewOfFile3`) as both the guest arena (1 GiB section chunks) and PS5 direct memory. `OwnStoreTarget(address, size)` resolves a guest range through `GuestArenaViewAddress_nid_no_patch` to a distinct host virtual address (`target != guest`). Because that second view never has its page protections armed by `MemoryCore`, the recode core can keep guest pages armed `PAGE_NOACCESS` (`GpuOwned`) while reading and writing their backing memory through the second view without triggering recursive CPU page faults.

**Current Linux behavior and impact:**
`GuestView`, `GuestArenaSetViewResolver_nid_no_patch`, `GuestArenaViewAddress_nid_no_patch`, and the resolver call in `OwnStoreTarget` are all gated under `#ifdef _WIN32`. On Linux, `OwnStoreTarget` returns `reinterpret_cast<void*>(address)`, `MirrorHost::View` rejects `target == reinterpret_cast<void*>(address)` and returns `nullptr`, and `MemoryCore::ViewedPieces` stays empty. As a result:
- **Zero pages ever enter `GpuOwned` state** (`leave` always routes to `leaveUnviewed`).
- Every GPU-written buffer or render target must be copied back to guest RAM via `DownloadAfterBatch` at `settleQueue` time and re-protected on every submission.
- Measured on Astro Bot with the view resolver disabled, `record` time jumps from `2.59 ms` to `100.27 ms` per frame (~76 MiB/frame of readbacks and ~38,000 protection transitions/frame).

**What to build on Linux:**
1. Remove the `#ifdef _WIN32` gate around `GuestArenaSetViewResolver_nid_no_patch` and `GuestArenaViewAddress_nid_no_patch` in [GuestArena.hpp](../../core/libs/prx/libc/include/GuestArena.hpp) and [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp), and enable the `GuestArenaViewAddress_nid_no_patch` call in `OwnStoreTarget` in [GuestMemory.cpp](../../core/libs/prx/libSceAgcDriver/Execution/src/GuestMemory.cpp).
2. Implement a Linux `GuestView` (or POSIX backend in [GuestView.cpp](../../core/libs/prx/libkernel/DirectMemory/GuestView.cpp)):
   - Reserve a contiguous second virtual range with `mmap(nullptr, viewBytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0)`.
   - **Direct memory:** `DirectMemory.cpp` already maintains `PhysicalFile()` via `memfd_create`. Mirror direct-memory mappings into the view window (`view + guestBytes + physical`) and/or mirror guest virtual direct-memory mappings (`mmap(..., PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, PhysicalFile(), offset)`) so contiguous guest direct-memory spans resolve to contiguous `PROT_READ | PROT_WRITE` view spans.
   - **Guest arena anonymous allocations:** Back arena commits on Linux with `memfd_create` 1 GiB chunks (matching Windows's 1 GiB section chunks) mapped `MAP_SHARED` at both the guest address (subject to `mprotect` arming) and `view + (guest - guestBase)` (permanently `PROT_READ | PROT_WRITE`). Support `Discard` via `fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, bytes)` or replacement `PROT_NONE` mappings as appropriate.

---

### 2. Host-Imported PM4 Label Regions (`LabelImports`)

**Files:**
- [LabelImports.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/LabelImports.cpp) (`LabelImports::import`)
- [GuestArena.hpp](../../core/libs/prx/libc/include/GuestArena.hpp) and [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) (`GuestArenaMapAliasForImport_nid_no_patch`)

**How Windows works:**
`LabelImports::import` aligns the 2 MiB label region to `VkPhysicalDeviceExternalMemoryHostPropertiesEXT::minImportedHostPointerAlignment`, obtains a permanent `PAGE_READWRITE` alias of the underlying section via `GuestArenaMapAliasForImport_nid_no_patch` (or `OwnStoreTarget` for direct memory), and imports that host pointer into a `HOST_VISIBLE | HOST_COHERENT` `VkBuffer` with `VK_EXT_external_memory_host` (`VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT`). GPU `EVENT_WRITE` / `WRITE_DATA` commands then write directly to the physical pages backing guest memory while guest virtual protections remain independent.

**Current Linux behavior and impact:**
`LabelImports::import` wraps the entire import body in `#ifndef _WIN32` -> `region.failed = true; return region;`. Every PM4 label write on Linux falls back to writing into `MirrorHost` device memory and scheduling `LandAfterBatch` CPU copies after fence completion. Note also lock order: fallback label landings must never invoke `OwnStoreTarget` while holding `GpuMutex` if another thread can hold `RecordMutex` waiting on `GpuMutex`.

**What to build on Linux:**
1. Once Item 1 (`GuestView` / `memfd`-backed shared views) is in place, implement `GuestArenaMapAliasForImport_nid_no_patch` on Linux (or resolve directly through the `GuestView` `PROT_READ | PROT_WRITE` mirror, since `GuestView` stays mapped and `PROT_READ | PROT_WRITE` for the lifetime of the backing).
2. Enable the `VK_EXT_external_memory_host` import path in [LabelImports.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/LabelImports.cpp) on Linux (`VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT` is widely supported by Mesa RADV and NVIDIA proprietary drivers on Linux over `MAP_SHARED` `memfd` mappings aligned to `minImportedHostPointerAlignment`). Keep the clean fallback (`region.failed = true`) when `vkGetMemoryHostPointerPropertiesEXT` rejects the pointer or the extension is absent.

---

### 3. Committed and Readable VMA Discovery (`Protector::ReadableRanges` and `Protector::ReadableSpan`)

**File:**
- [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) (`Protector::ReadableRanges`, `Protector::ReadableSpan`)

**How Windows works:**
`ReadableRanges` walks `[address, address + size)` with `VirtualQuery`, returning only sub-ranges where `State == MEM_COMMIT` and `Protect` is readable without `PAGE_GUARD` or `PAGE_NOACCESS`. `ReadableSpan` returns the contiguous end of the readable `MEMORY_BASIC_INFORMATION` region so callers skip whole regions in one step.

**Current Linux behavior and impact:**
- `ReadableRanges(address, size)` ignores VMA state and unconditionally returns `{{address, size}}` whenever `size != 0`. When `MemoryCore` evaluates conservative buffer bounds (`leaveUnviewed` / `ConsumeDirtyIn`), any unmapped gap or `PROT_NONE` guard page inside that range is misclassified as open readable CPU memory (`mark.open`), risking faults during upload or CPU write-back.
- `ReadableSpan(address, limit)` calls `Readable(address)` and returns at most `address + PageBytes` (4 KiB), forcing callers to probe page by page instead of advancing across multi-megabyte VMAs.

**What to build on Linux:**
Implement a fast Linux VMA query helper in [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp):
- **Primary fast path (Linux 6.11+):** Keep a cached `O_RDONLY | O_CLOEXEC` file descriptor to `/proc/self/maps` and issue `ioctl(fd, PROCMAP_QUERY, &query)` (`<linux/fs.h>`) with `PROCMAP_QUERY_COVERING_OR_NEXT_VMA` to iterate VMAs across `[address, address + size)` with zero text parsing and no global `mmap_lock` full-file formatting overhead.
- **Fallback (older kernels where `PROCMAP_QUERY` returns `ENOTTY` / `EINVAL`):** Scan `/proc/self/maps` over `[address, address + size)` into a stack/small buffer (or consult an internal interval map maintained by `GuestArena` / `DirectMemory` for guest ranges).
- Emit only sub-ranges whose VMA flags include `VM_READ` (`PROCMAP_QUERY_VMA_READABLE` / `'r'` in maps) and return the clamped VMA end in `ReadableSpan`.

---

### 4. Batched Page Readability Queries (`Protector::QueryReadableBatch`)

**File:**
- [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) (`Protector::QueryReadableBatch`, `Protector::Readable`)

**How Windows works:**
`QueryReadableBatch` chunks the input page array into batches of 1,024 `PSAPI_WORKING_SET_EX_INFORMATION` entries and queries page validity + protection attributes in one `K32QueryWorkingSetEx` syscall per 1,024 pages, falling back to `Readable()` only for committed pages not yet faulted into the working set.

**Current Linux behavior and impact:**
`QueryReadableBatch` loops over `count` pages and calls `Readable(pages[i])`, which issues a separate `process_vm_readv(getpid(), ...)` syscall per 4 KiB page while holding `MemoryCore` locks.

**What to build on Linux:**
Sort or walk the sorted `pages[0..count)` array against the VMA iterator from Item 3 (`PROCMAP_QUERY` covering-or-next VMA):
- A single VMA query covers every page falling inside `[vmaStart, vmaEnd)`, turning thousands of per-page `process_vm_readv` syscalls into a handful of VMA lookups.
- Note that on Linux, a mapped VMA with `PROT_READ` is readable even before physical frames are demand-zero faulted (unlike `mincore`, which reports resident pages only and returns `0` for valid demand-zero anonymous pages), so checking VMA existence + `PROT_READ` accurately matches Windows `MEM_COMMIT` + readable protection semantics.

---

## Tier 2: Memory-Protection Correctness and Syscall Safety

### 5. Protection Ownership and Syscall Buffer Pinning (`TrackProtect` and `HostWrite`)

**Files:**
- [MemoryCore.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/MemoryCore.cpp) (`MemoryCore::Install`)
- [GuestArena.hpp](../../core/libs/prx/libc/include/GuestArena.hpp) and [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) (`GuestArenaTrackProtect_nid_no_patch`, `GuestArenaBeginHostWrite_nid_postfix`, `GuestArenaEndHostWrite_nid_postfix`, `GuestArenaPinWritable_nid_postfix`)

**How Windows works:**
`MemoryCore::Install()` registers `GuestArenaTrackProtect_nid_no_patch` via `protector.Track(...)`. Whenever `MemoryCore` changes page protections (`ReadWrite`, `ReadOnly`, `NoAccess`), `WindowsMappings::TrackProtect` clamps permissions to the guest's requested `sceKernelMprotect` ceiling and skips re-arming any page currently pinned by an active `GuestArena::HostWrite` (see [CONVENTIONS.md](CONVENTIONS.md#host-writes-into-guest-memory)) or `PinWritable` scope.

**Current Linux behavior and impact:**
`protector.Track(&GuestArena::GuestArenaTrackProtect_nid_no_patch)` in [MemoryCore.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/MemoryCore.cpp) is compiled only under `#ifdef _WIN32`, and `GuestArena` has no POSIX protection-tracking table:
1. If thread A enters a `GuestArena::HostWrite` scope before a blocking `read` / `pread` / `recvmsg` into guest memory and thread B concurrently runs `MemoryCore` arming (`PROT_READ` or `PROT_NONE`) over that page, the Linux kernel will not invoke user-space `SIGSEGV` `gpuFault` from inside the syscall—it returns `EFAULT` to the caller.
2. When `MemoryCore` disarms a page back to `ReadWrite`, raw `mprotect(..., PROT_READ | PROT_WRITE)` ignores whether the guest originally mapped that page `PROT_READ`-only or `PROT_READ | PROT_EXEC`.

**What to build on Linux:**
1. Extract the platform-independent page-cap and `HostWrite` / `PinWritable` refcount interval tracking from `WindowsMappings` in [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) (or share it across Windows and POSIX) so `GuestArenaSetProtection_nid_postfix`, `GuestArenaBeginHostWrite_nid_postfix`, `GuestArenaEndHostWrite_nid_postfix`, `GuestArenaPinWritable_nid_postfix`, and `GuestArenaUnpinWritable_nid_postfix` maintain per-range guest caps and pin counts on Linux.
2. Implement `GuestArenaTrackProtect_nid_no_patch` on POSIX using `::mprotect` while honoring active pin counts and guest protection caps (including `PROT_EXEC` where granted by the guest), and wire `protector.Track(&GuestArena::GuestArenaTrackProtect_nid_no_patch)` unconditionally in `MemoryCore::Install()`.

---

### 6. Split `mprotect` Across Unmapped Holes (`Protector::protect`)

**File:**
- [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) (`Protector::protect`)

**How Windows works:**
When a single `VirtualProtect` call fails over `[address, address + size)` because the range spans multiple allocations or uncommitted holes, `Protector::protect` walks the span with `VirtualQuery`, protects each `MEM_COMMIT` sub-range individually, and records `splitCalls` and `skippedBytes` telemetry.

**Current Linux behavior and impact:**
Linux calls `::mprotect(reinterpret_cast<void*>(address), size, mode)` once. On Linux, `mprotect` returns `-1` with `errno == ENOMEM` if any page in `[address, address + size)` is unmapped (and leaves protection changes after the hole unapplied), causing `Protector::protect` to increment `failedCalls` and return `false`.

**What to build on Linux:**
When `::mprotect` fails with `errno == ENOMEM`, walk the mapped VMAs inside `[address, address + size)` using the VMA helper from Item 3, apply `::mprotect` to each mapped sub-range, and update `splitCalls`, `skippedBytes`, and `failedCalls` identically to the Windows fallback.

---

### 7. Main Executable Image Guard (`gameImage` and `clipsGameImage`)

**File:**
- [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) (`gameImage`, `clipsGameImage`)

**How Windows works:**
`gameImage()` caches `[base, base + SizeOfImage)` of the main executable (`GetModuleHandleW(nullptr)` + PE `OptionalHeader.SizeOfImage`). `clipsGameImage` rejects any `Protector` operation intersecting that span (`clippedCalls`), preventing conservative GPU buffer spans from stripping execute permission on game code or arming `.rdata`/`.data`/`.bss` pages inside the main module image.

**Current Linux behavior and impact:**
`gameImage()` returns `{0, 0}` on non-Windows builds, disabling `clipsGameImage`.

**What to build on Linux:**
Populate `gameImage()` via `dl_iterate_phdr` (`<link.h>`): locate the main executable entry (`info->dlpi_name == nullptr || info->dlpi_name[0] == '\0'`) or any guest relinked ELF segments, compute `[minLoadVaddr, maxLoadVaddrEnd)` across its `PT_LOAD` program headers (`info->dlpi_addr + phdr.p_vaddr`), and return that range (or check segment intervals if `PT_LOAD` mappings have large gaps).

---

## Tier 3: Diagnostics and Streaming I/O

### 8. Windowed Memory-Mapped Pipeline Cache Saves (`MappedCacheFile`)

**File:**
- [PipelineCache.cpp](../../core/libs/prx/libSceAgcDriver/Graphics/src/PipelineCache.cpp) (`MappedCacheFile`, `PipelineCache::saveToDisk`)

**How Windows works:**
`MappedCacheFile` creates `.tmp`, extends it to `totalSize` with `SetFilePointerEx` + `SetEndOfFile`, creates a read-write file mapping, and maps sliding views aligned to `dwAllocationGranularity` so `vkGetPipelineCacheData` and merged cache entries stream directly into the page cache without allocating a giant heap buffer, finishing with `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)`.

**Current Linux behavior and impact:**
`saveToDisk` falls back to `std::vector<std::byte> bytes(totalSize)` and writes the entire buffer with `std::ofstream`, causing transient multi-hundred-MiB allocations on large shader caches.

**What to build on Linux:**
Implement a POSIX `MappedCacheFile` in [PipelineCache.cpp](../../core/libs/prx/libSceAgcDriver/Graphics/src/PipelineCache.cpp) using `::open(..., O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)`, `::ftruncate(fd, totalSize)`, sliding `::mmap(nullptr, mapLen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alignedOffset)` windows aligned to `sysconf(_SC_PAGE_SIZE)`, `::munmap`, `::close`, and atomic `std::filesystem::rename` / `::rename`.

---

### 9. Region Kind and Section-Backed Queries (`Protector::RegionKind` and `Protector::SectionBacked`)

**File:**
- [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) (`Protector::RegionKind`, `Protector::SectionBacked`)

**How Windows works:**
Inspects `MEMORY_BASIC_INFORMATION::Type` and `State` to classify an address as `"free"`, `"reserve"`, `"mapped"`, `"private"`, or `"image"`, and reports `SectionBacked(address)` as `MEM_COMMIT && Type == MEM_MAPPED`.

**Current Linux behavior and impact:**
Always returns `"unknown"` and `false`, reducing diagnostic clarity in recode fault/residency reports.

**What to build on Linux:**
Use the VMA query helper from Item 3:
- No covering VMA -> `"free"`.
- Covering VMA with `PROT_NONE` -> `"reserve"` (matching POSIX guard/uncommitted arena reservations).
- Covering VMA with `VM_MAYSHARE` / `MAP_SHARED` (including `memfd` guest/direct-memory views) -> `"mapped"` and `SectionBacked == true`.
- File-backed private VMA (`inode != 0`, private) -> `"image"`.
- Anonymous private VMA -> `"private"`.

---

### 10. Fault-Site PC Tracking and Symbolization (`FaultSites`)

**Files:**
- [FaultSites.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/FaultSites.cpp) (`FaultSites::Install`, `moduleOf`, `FaultSites::WriteReport`)
- [GuestArena.hpp](../../core/libs/prx/libc/include/GuestArena.hpp) and [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) (`GuestArenaSetGpuFaultSiteHook_nid_no_patch`, `gpuFault`)

**How Windows works:**
When `APS5_RECODE_FAULT_SITES` is set (see [ENVIRONMENT.md](ENVIRONMENT.md)), the VEH handler in `GuestArena.cpp` passes `(ExceptionRecord->ExceptionInformation[1], write, ContextRecord->Rip)` to `gpuFaultSiteHook`. `FaultSites` aggregates fault counts per instruction pointer in a lock-free hash table and resolves module names + RVA offsets with `GetModuleHandleExW` on shutdown.

**Current Linux behavior and impact:**
`FaultSites::Install()` is `#ifdef _WIN32`, `gpuFault` in [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) never calls `gpuFaultSiteHook`, and `moduleOf` has no POSIX symbolizer.

**What to build on Linux:**
1. Move `gpuFaultSiteHook` and `GuestArenaSetGpuFaultSiteHook_nid_no_patch` outside `#ifdef _WIN32` in [GuestArena.hpp](../../core/libs/prx/libc/include/GuestArena.hpp) and [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp).
2. In `gpuFault`, extract the faulting instruction pointer from `ucontext_t` (`uc_mcontext.gregs[REG_RIP]` on Linux x86_64, `uc_mcontext.pc` on Linux aarch64) and invoke `gpuFaultSiteHook(faultAddr, isWrite, rip)` whenever `handler(faultAddr, isWrite)` returns `true`.
3. Enable `FaultSites::Install()` on Linux and implement `moduleOf(rip)` with `dladdr(reinterpret_cast<void*>(rip), &info)` (`dli_fname` basename + `rip - reinterpret_cast<std::uintptr_t>(info.dli_fbase)`).

---

## Recommended Bring-Up Order

1. **VMA queries (`Protector::ReadableRanges`, `ReadableSpan`, `QueryReadableBatch`, split `protect`, `gameImage`):** Self-contained inside [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp); immediately eliminates unmapped-hole misclassification, `ENOMEM` split-span protection failures, and per-page `process_vm_readv` overhead.
2. **POSIX protection tracking & `HostWrite` pinning (`GuestArena` + `MemoryCore::Install`):** Prevents `EFAULT` races when file/socket syscalls write into GPU-watched guest memory and preserves guest `PROT_READ` / `PROT_EXEC` caps.
3. **Second-view `memfd` mapping (`GuestView` + `OwnStoreTarget`):** Unlocks `GpuOwned` residency on Linux and removes the ~40x `record` / `settleQueue` readback bottleneck.
4. **Host-imported labels (`LabelImports`):** Builds directly on the `memfd` second view to eliminate post-batch CPU label copies via `VK_EXT_external_memory_host`.
5. **Diagnostics and cache streaming (`FaultSites`, `RegionKind`, `MappedCacheFile`):** Completes parity for profiling and large-cache disk saves.
