# Recode GPU Core: Linux Implementation Guide

The unified recode GPU core (`core/libs/prx/libSceAgcDriver/Unified`) builds on Linux and activates the recode route by default through [RouteDefaults.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/RouteDefaults.cpp). Most Tier 1/2 Linux host-OS primitives for `GpuOwned` page residency, host-imported PM4 labels, and VMA-batched readability/protection queries are now implemented; a small set of POSIX hooks (anonymous guest-arena `memfd` second views, `TrackProtect` syscall pinning, windowed `MappedCacheFile`, and `FaultSites` symbolization) remain open.

This guide records what already works on Linux, tracks the status of all ten platform mechanisms across `Unified`, `Graphics`, `libc`, and `libkernel`, and specifies what remains to be built.

## What Already Works on Linux

- **Signal-based GPU page-fault hook:** [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) installs `SIGSEGV` and `SIGBUS` handlers (`SA_SIGINFO | SA_ONSTACK | SA_RESTART`) in `GuestArenaSetGpuFaultHandler_nid_no_patch` and decodes read vs. write faults on Linux x86_64 from `uc_mcontext.gregs[REG_ERR]`.
- **Direct-memory and flexible-memory RW second views (`GpuOwned` residency):** [DirectMemory.cpp](../../core/libs/prx/libkernel/DirectMemory/DirectMemory.cpp) maintains permanent `PROT_READ | PROT_WRITE` `MAP_SHARED` views over the PS5 physical direct-memory `memfd` (`LinuxDirectView()`) and flexible-memory `memfd` descriptors, registered through `GuestArenaSetViewResolver_nid_no_patch` and served via a lock-free view cache to `OwnStoreTarget` ([GuestMemory.cpp](../../core/libs/prx/libSceAgcDriver/Execution/src/GuestMemory.cpp)) and `MirrorHost::View` ([MirrorHost.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/MirrorHost.cpp)).
- **Host-imported PM4 labels over viewed mappings (`LabelImports`):** [LabelImports.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/LabelImports.cpp) resolves aligned 2 MiB label spans on Linux through `GuestArenaViewAddress_nid_no_patch` and imports them via `VK_EXT_external_memory_host` (`VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT`), falling back cleanly when unviewed or unsupported.
- **Linux VMA discovery, batched readability, split `mprotect`, and ELF image guard (`Protector`):** [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) queries VMAs on Linux with `PROCMAP_QUERY` (`ioctl` on `/proc/self/maps` on Linux 6.11+, falling back to `/proc/self/maps` scanning on older kernels) to implement `ReadableRanges`, `ReadableSpan`, `QueryReadableBatch`, `RegionKind`, `SectionBacked`, VMA-split `mprotect` on `ENOMEM`, and `dl_iterate_phdr` `gameImage()` protection clipping.
- **Available-RAM shader build budget:** [BuildBudget.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/BuildBudget.cpp) queries free physical memory on Linux via `sysconf(_SC_AVPHYS_PAGES) * sysconf(_SC_PAGESIZE)`.

## Implementation Checklist

| # | Tier | Status | Component | Primary Files | Remaining Gap / Notes |
|---|---|---|---|---|---|
| 1 | Tier 1 | **Partial (Direct + Flexible done)** | Second-view guest memory mapping (`GuestView` / `OwnStoreTarget`) | [DirectMemory.cpp](../../core/libs/prx/libkernel/DirectMemory/DirectMemory.cpp), [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp), [GuestMemory.cpp](../../core/libs/prx/libSceAgcDriver/Execution/src/GuestMemory.cpp) | Direct and flexible memory resolve to RW second views (`GpuOwned` enabled); anonymous `GuestArena` heap allocations still use `MAP_PRIVATE | MAP_ANONYMOUS` without a `memfd` view |
| 2 | Tier 1 | **Partial (Direct + Flexible done)** | Host-imported PM4 label regions (`LabelImports`) | [LabelImports.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/LabelImports.cpp), [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) | Enabled on Linux over `GuestArenaViewAddress_nid_no_patch`; anonymous-arena labels fall back until Item 1 adds `memfd` arena chunks |
| 3 | Tier 1 | **Done** | Committed/readable VMA discovery (`ReadableRanges` / `ReadableSpan`) | [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) | Implemented via `PROCMAP_QUERY` (`PROCMAP_QUERY_COVERING_OR_NEXT_VMA`) with `/proc/self/maps` fallback |
| 4 | Tier 1 | **Done** | Batched page readability queries (`QueryReadableBatch`) | [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp), [PageTable.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/PageTable.cpp) | Caches VMA/unmapped spans across batches and skips non-busy pages during `ConsumeDirtyIn` preparation |
| 5 | Tier 2 | **Open** | Protection tracking & `HostWrite` syscall pinning (`TrackProtect`) | [MemoryCore.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/MemoryCore.cpp), [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) | `MemoryCore` calls raw `mprotect` without arena cap tracking or `HostWrite` pins; blocking syscalls into armed guest pages can hit `EFAULT` |
| 6 | Tier 2 | **Done** | Split `mprotect` across unmapped holes (`Protector::protect`) | [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) | Splits across mapped VMAs via `linuxQueryVma` when `mprotect` returns `ENOMEM` |
| 7 | Tier 2 | **Done** | Main executable image guard (`gameImage` / `clipsGameImage`) | [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) | Populated via `dl_iterate_phdr` across main executable `PT_LOAD` segments |
| 8 | Tier 3 | **Open** | Windowed `mmap` pipeline cache saves (`MappedCacheFile`) | [PipelineCache.cpp](../../core/libs/prx/libSceAgcDriver/Graphics/src/PipelineCache.cpp) | Allocates one contiguous `std::vector<std::byte>` when saving pipeline caches |
| 9 | Tier 3 | **Done** | Region kind & section-backed queries (`RegionKind` / `SectionBacked`) | [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) | Classifies `"free"`, `"reserved"`, `"mapped"`, `"image"`, and `"private"` via `linuxQueryVma` |
| 10 | Tier 3 | **Open** | Fault-site PC hook & symbolization (`FaultSites`) | [FaultSites.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/FaultSites.cpp), [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) | `FaultSites::Install` is `#ifdef _WIN32` only; `gpuFault` does not report faulting `RIP` |

---

## Tier 1: Performance and Correctness Blockers

### 1. Second-View Guest Memory Mapping (`GuestView` and `OwnStoreTarget`) — *Partial (Direct + Flexible Done)*

**Files:**
- [DirectMemory.cpp](../../core/libs/prx/libkernel/DirectMemory/DirectMemory.cpp) (`LinuxDirectView`, `FlexibleDescriptor::view`, `RegisterSharedBacking`, `GuestViewAddress_nid_no_patch`)
- [GuestArena.hpp](../../core/libs/prx/libc/include/GuestArena.hpp) and [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) (`GuestArenaSetViewResolver_nid_no_patch`, `GuestArenaViewAddress_nid_no_patch`)
- [GuestMemory.cpp](../../core/libs/prx/libSceAgcDriver/Execution/src/GuestMemory.cpp) (`OwnStoreTarget`, `copyOwnBytes`)
- [MirrorHost.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/MirrorHost.cpp) and [MemoryCoreOwned.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/MemoryCoreOwned.cpp)

**Implemented on Linux:**
- `GuestArenaSetViewResolver_nid_no_patch` and `GuestArenaViewAddress_nid_no_patch` are exposed unconditionally across platforms, and `OwnStoreTarget` / `copyOwnBytes` in [GuestMemory.cpp](../../core/libs/prx/libSceAgcDriver/Execution/src/GuestMemory.cpp) resolve through `GuestArenaViewAddress_nid_no_patch` on `#if defined(_WIN32) || defined(__linux__)`.
- [DirectMemory.cpp](../../core/libs/prx/libkernel/DirectMemory/DirectMemory.cpp) creates a permanent `PROT_READ | PROT_WRITE` `MAP_SHARED` mapping (`LinuxDirectView()`) over `PhysicalFile()` (`DIRECT_MEMORY_SIZE`) and permanent `PROT_READ | PROT_WRITE` `MAP_SHARED` mappings over `FlexibleDescriptor` `memfd`s.
- `GuestViewAddress_nid_no_patch` serves contiguous direct-memory and flexible-memory spans lock-free through `g_directViewCache`, unlocking `GpuOwned` page residency for all PS5 direct-memory and flexible-memory GPU buffers and targets (eliminating the ~40x `record` / `settleQueue` readback bottleneck).

**What remains to build on Linux:**
- **Guest arena anonymous allocations (`malloc` / anonymous `mmap`):** Back anonymous guest-arena commits on Linux with `memfd_create` 1 GiB chunks (matching Windows's 1 GiB section chunks in [GuestView.cpp](../../core/libs/prx/libkernel/DirectMemory/GuestView.cpp)) mapped `MAP_SHARED` at both the guest address (subject to `mprotect` arming) and a permanently `PROT_READ | PROT_WRITE` second view. Support `Discard` via `fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, bytes)`.

---

### 2. Host-Imported PM4 Label Regions (`LabelImports`) — *Partial (Direct + Flexible Done)*

**Files:**
- [LabelImports.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/LabelImports.cpp) (`LabelImports::import`)
- [DirectMemory.cpp](../../core/libs/prx/libkernel/DirectMemory/DirectMemory.cpp) (`GuestViewAddress_nid_no_patch`)

**Implemented on Linux:**
`LabelImports::import` is enabled on Linux: it resolves the aligned 2 MiB label window through `GuestArenaViewAddress_nid_no_patch` (verifying `context.hostImportAlignment` alignment) and imports the permanent `PROT_READ | PROT_WRITE` view into a `HOST_VISIBLE | HOST_COHERENT` `VkBuffer` via `VK_EXT_external_memory_host` (`VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT`), falling back cleanly (`region.failed = true`) if the span is not contiguous in the second view or the driver rejects the host pointer.

**What remains to build on Linux:**
Once anonymous `GuestArena` commits are backed by `memfd` second views (Item 1), PM4 labels allocated in anonymous guest-arena memory will automatically resolve through `GuestArenaViewAddress_nid_no_patch` as well.

---

### 3. Committed and Readable VMA Discovery (`Protector::ReadableRanges` and `Protector::ReadableSpan`) — *Done*

**File:**
- [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) (`linuxQueryVma`, `Protector::ReadableRanges`, `Protector::ReadableSpan`)

**Implemented on Linux:**
`linuxQueryVma` queries `/proc/self/maps` via `ioctl(fd, PROCMAP_QUERY, &query)` (`PROCMAP_QUERY_COVERING_OR_NEXT_VMA` on Linux 6.11+) and falls back to scanning `/proc/self/maps` when `PROCMAP_QUERY` is unavailable (`ENOTTY` / older kernels). `ReadableRanges` emits only readable (`VM_READ`) VMA sub-ranges across `[address, address + size)`, and `ReadableSpan` returns the full `[vma.start, vma.end)` span.

---

### 4. Batched Page Readability Queries (`Protector::QueryReadableBatch`) — *Done*

**Files:**
- [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) (`Protector::QueryReadableBatch`)
- [PageTable.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/PageTable.cpp) and [MemoryCore.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/MemoryCore.cpp) (`ConsumeDirtyIn`)

**Implemented on Linux (and optimized cross-platform):**
`PageTable::ConsumeDirtyIn` filters its `prepare` batch to pages that can actually invoke `written` (busy or write-streaking pages), and `Protector::QueryReadableBatch` caches `[vmaBegin, vmaEnd)` (including unmapped holes returned by `PROCMAP_QUERY_COVERING_OR_NEXT_VMA`) so multi-megabyte or multi-gigabyte spans resolve in a handful of VMA queries instead of per-page `process_vm_readv` syscalls.

---

## Tier 2: Memory-Protection Correctness and Syscall Safety

### 5. Protection Ownership and Syscall Buffer Pinning (`TrackProtect` and `HostWrite`) — *Open*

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

### 6. Split `mprotect` Across Unmapped Holes (`Protector::protect`) — *Done*

**File:**
- [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) (`Protector::protect`)

**Implemented on Linux:**
When `::mprotect` fails with `errno == ENOMEM`, `Protector::protect` walks mapped VMAs across `[address, address + size)` via `linuxQueryVma(cursor, true, vma)`, protects each mapped sub-range individually, and updates `splitCalls`, `skippedBytes`, and `failures` identically to Windows.

---

### 7. Main Executable Image Guard (`gameImage` and `clipsGameImage`) — *Done*

**File:**
- [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) (`gameImage`, `clipsGameImage`)

**Implemented on Linux:**
`gameImage()` uses `dl_iterate_phdr` (`<link.h>`) to locate the main executable entry (`dlpi_name == nullptr || dlpi_name[0] == '\0'`) and computes the page-aligned `[minLoadVaddr, maxLoadVaddrEnd)` span across its `PT_LOAD` program headers so `clipsGameImage` protects executable code and main-module data segments from GPU page arming.

---

## Tier 3: Diagnostics and Streaming I/O

### 8. Windowed Memory-Mapped Pipeline Cache Saves (`MappedCacheFile`) — *Open*

**File:**
- [PipelineCache.cpp](../../core/libs/prx/libSceAgcDriver/Graphics/src/PipelineCache.cpp) (`MappedCacheFile`, `PipelineCache::saveToDisk`)

**How Windows works:**
`MappedCacheFile` creates `.tmp`, extends it to `totalSize` with `SetFilePointerEx` + `SetEndOfFile`, creates a read-write file mapping, and maps sliding views aligned to `dwAllocationGranularity` so `vkGetPipelineCacheData` and merged cache entries stream directly into the page cache without allocating a giant heap buffer, finishing with `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)`.

**Current Linux behavior and impact:**
`saveToDisk` falls back to `std::vector<std::byte> bytes(totalSize)` and writes the entire buffer with `std::ofstream`, causing transient multi-hundred-MiB allocations on large shader caches.

**What to build on Linux:**
Implement a POSIX `MappedCacheFile` in [PipelineCache.cpp](../../core/libs/prx/libSceAgcDriver/Graphics/src/PipelineCache.cpp) using `::open(..., O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)`, `::ftruncate(fd, totalSize)`, sliding `::mmap(nullptr, mapLen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alignedOffset)` windows aligned to `sysconf(_SC_PAGE_SIZE)`, `::munmap`, `::close`, and atomic `std::filesystem::rename` / `::rename`.

---

### 9. Region Kind and Section-Backed Queries (`Protector::RegionKind` and `Protector::SectionBacked`) — *Done*

**File:**
- [Protector.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp) (`Protector::RegionKind`, `Protector::SectionBacked`)

**Implemented on Linux:**
Uses `linuxQueryVma` to classify addresses as `"free"` (no VMA), `"reserved"` (`PROT_NONE`), `"mapped"` (`VM_MAYSHARE` / `MAP_SHARED`, with `SectionBacked == true`), `"image"` (private file-backed VMA with `inode != 0`), or `"private"` (anonymous private VMA).

---

### 10. Fault-Site PC Tracking and Symbolization (`FaultSites`) — *Open*

**Files:**
- [FaultSites.cpp](../../core/libs/prx/libSceAgcDriver/Unified/src/FaultSites.cpp) (`FaultSites::Install`, `moduleOf`, `FaultSites::WriteReport`)
- [GuestArena.hpp](../../core/libs/prx/libc/include/GuestArena.hpp) and [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) (`GuestArenaSetGpuFaultSiteHook_nid_no_patch`, `gpuFault`)

**How Windows works:**
When `APS5_RECODE_FAULT_SITES` is set (see [ENVIRONMENT.md](ENVIRONMENT.md)), the VEH handler in `GuestArena.cpp` passes `ExceptionRecord->ExceptionAddress` to `gpuFaultSiteHook`. `FaultSites` aggregates fault counts per instruction pointer in a lock-free hash table and resolves module names + RVA offsets with `GetModuleHandleExW` on shutdown.

**Current Linux behavior and impact:**
`FaultSites::Install()` is `#ifdef _WIN32`, `gpuFault` in [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp) never calls `gpuFaultSiteHook`, and `moduleOf` has no POSIX symbolizer.

**What to build on Linux:**
1. Move `gpuFaultSiteHook` and `GuestArenaSetGpuFaultSiteHook_nid_no_patch` outside `#ifdef _WIN32` in [GuestArena.hpp](../../core/libs/prx/libc/include/GuestArena.hpp) and [GuestArena.cpp](../../core/libs/prx/libc/src/GuestArena.cpp).
2. In `gpuFault`, extract the faulting instruction pointer from `ucontext_t` (`uc_mcontext.gregs[REG_RIP]` on Linux x86_64, `uc_mcontext.pc` on Linux aarch64) and invoke `gpuFaultSiteHook(rip)` when `gpuFaultHandler` handles a fault.
3. Enable `FaultSites::Install()` on Linux and implement `moduleOf(rip)` with `dladdr(reinterpret_cast<void*>(rip), &info)` (`dli_fname` basename + `rip - reinterpret_cast<std::uintptr_t>(info.dli_fbase)`).

---

## Recommended Next Steps

1. **POSIX protection tracking & `HostWrite` pinning (`GuestArena` + `MemoryCore::Install`, Item 5):** Prevents `EFAULT` races when blocking file/socket syscalls write into GPU-watched guest pages and preserves guest `PROT_READ` / `PROT_EXEC` caps across `MemoryCore` re-opens.
2. **Anonymous guest-arena `memfd` 1 GiB chunks (remaining part of Items 1 & 2):** Extends second-view `GpuOwned` residency and `VK_EXT_external_memory_host` label imports from direct/flexible memory to anonymous `malloc` / `GuestArena` heap allocations.
3. **Diagnostics and cache streaming (`FaultSites` Item 10, `MappedCacheFile` Item 8):** Completes profiling parity for `APS5_RECODE_FAULT_SITES` and eliminates transient heap spikes during large pipeline-cache saves.
