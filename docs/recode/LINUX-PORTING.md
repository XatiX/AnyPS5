# Linux Porting Contributors Guide (`recode/main`)

This guide tracks every Windows-only (`_WIN32`) code path built or modified for the AnyPS5 GPU driver recode (`recode/main`) that still needs a Linux equivalent, along with what is already portable or implemented on Linux.

**Maintenance rule:** Keep this file updated whenever any Windows-only (`_WIN32`) path, hook, or fallback is added, changed, or ported to Linux.

---

## 1. High-Priority Runtime & Performance Gaps (Windows-only today)

### 1.1 Fast Host-Write Hook (`APS5_RECODE_FAST_HOST_WRITES`) & Protection-Owner Tracking

- **Files:**
  - `core/libs/prx/libSceAgcDriver/Unified/src/MemoryCore.cpp` (`Install` / `Uninstall`, `#ifdef _WIN32` at lines 187–197, 216–218)
  - `core/libs/prx/libc/src/GuestArena.cpp` (`GuestArenaTrackProtect_nid_no_patch`, `GuestArenaSetGpuHostWriteFastHook_nid_no_patch`, `GuestArenaPinWritable_nid_postfix`)
  - `core/libs/prx/libc/include/WindowsMappings.hpp`
- **What Windows does:**
  - `MemoryCore::Install()` registers `tryPrepareGuestHostWrite` via `GuestArenaSetGpuHostWriteFastHook_nid_no_patch`, which avoids the slow `MemoryCore` mutex path on host writes to guest-mapped memory (`APS5_RECODE_FAST_HOST_WRITES`).
  - When `APS5_RECODE_NO_PROTECT_OWNER` is unset, `protector.Track(GuestArena::GuestArenaTrackProtect_nid_no_patch)` tracks page protection caps and pinned pages in `WindowsMappings` (using a coalesced interval map `coreCaps` rather than per-4 KiB-page entries, and skipping no-op `VirtualProtect` syscalls in `trackProtectLocked` when `cap == CapNone` over uncapped guest views) so guest `mprotect`/`VirtualProtect` calls and HLE host writes coordinate without racing the GPU fault handler.
- **What Linux does today:**
  - `MemoryCore::Install()` skips `GuestArenaSetGpuHostWriteFastHook_nid_no_patch` and `protector.Track(...)`, falling back to `prepareGuestHostWrite` (`GuestArenaSetGpuHostWriteHook_nid_no_patch`) without protection-owner tracking.
- **Linux equivalent needed:**
  - Implement a Linux mapping/protection tracker (matching `WindowsMappings::TrackProtect` / `Pin` semantics for `SIGSEGV` + `mprotect` coordination), wire `GuestArenaSetGpuHostWriteFastHook_nid_no_patch(tryPrepareGuestHostWrite)`, and wire `protector.Track(GuestArena::GuestArenaTrackProtect_nid_no_patch)` in `MemoryCore::Install()`/`Uninstall()`.

### 1.2 `Protector::ReadableRanges` VMA Batching

- **Files:** `core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp` (lines 347–389)
- **What Windows does:**
  - Walks contiguous committed/readable regions with `VirtualQuery`, merging adjacent readable spans in one region-sized step per VMA.
- **What Linux does today:**
  - Falls through to the generic `#else` loop, calling `Readable(cursor)` one 4 KiB page at a time (each call issues a `process_vm_readv` syscall).
- **Linux equivalent needed:**
  - Add an `#elif defined(__linux__)` branch using the existing `linuxQueryVma(cursor, true, vma)` helper (already implemented in `Protector.cpp` and used by `QueryReadableBatch`, `RegionKind`, and `SectionBacked`) to step by full VMA extents `[vma.start, vma.end)` instead of 4 KiB pages.

### 1.3 Linux `QueryReadableBatch` / `Readable` Tuning (Optional Perf)

- **Files:** `core/libs/prx/libSceAgcDriver/Unified/src/Protector.cpp` (`Readable` lines 217–236, `QueryReadableBatch` lines 238–313)
- **What Linux does today:**
  - `Readable` uses `process_vm_readv` (1-byte probe).
  - `QueryReadableBatch` uses `linuxQueryVma` (`/proc/self/maps` scan cached per VMA).
- **Linux equivalent / tuning:**
  - Already functional. If `ConsumeDirtyIn` shows `/proc/self/maps` parsing overhead on Linux, consider caching VMA generations, `PROCMAP_QUERY` ioctl (Linux 6.11+), or `mincore()` for residency checks.

### 1.4 `MEM_WRITE_WATCH` Core Dirty Tracking (`APS5_RECODE_WRITE_WATCH`)

- **Files:**
  - `core/libs/prx/libc/include/WindowsMappings.hpp` (`CoreWatchReset`, `CoreWatchPoll`, `coreWatchSpanEnd`)
  - `core/libs/prx/libc/src/GuestArena.cpp` (`GuestArenaCoreWatchReset_nid_no_patch`, `GuestArenaCoreWatchPoll_nid_no_patch`)
  - `core/libs/prx/libSceAgcDriver/Unified/src/MemoryCore.cpp` (`writeWatchEnabled`, `pollWatchedRuns`, `tryPromoteToWatch`, `Register`, `MakeResident`)
  - `core/libs/prx/libSceAgcDriver/Unified/src/MemoryCoreOwned.cpp` (`tryPromoteToWatch` across `Reclaim` paths)
- **What Windows does:**
  - Promotes `Protection::ReadOnly` changes (on consume re-arm, `Register`, `MakeResident`, and `Reclaim`) on private and watched resident `MEM_WRITE_WATCH` guest spans (`coreWatchSpanEnd` allows watched resident spans even after past host imports) into `PageTable` watched bits (`ResetWriteWatch`), and polls modified pages via `GetWriteWatch(WRITE_WATCH_FLAG_RESET)` in `ConsumeDirty` / `ConsumeDirtyIn` / `TakeForGpu` / `CollectWrites`, eliminating `VirtualProtect` + page-fault traps on those pages.
- **What Linux does today:**
  - `writeWatchEnabled()` returns `false` on non-Windows (`GuestArenaCoreWatchReset_nid_no_patch` / `CoreWatchPoll` are `#ifdef _WIN32`-only), so Linux stays cleanly on `mprotect` + `SIGSEGV` page-fault tracking.
- **Linux equivalent needed:**
  - Soft-dirty PTEs (`/proc/self/pagemap` + `/proc/self/clear_refs`) or `uffd-wp` (`userfaultfd` write-protect / `PAGEMAP_SCAN` ioctl on Linux 6.7+) if `mprotect` fault overhead becomes a bottleneck on Linux.

### 1.5 `CoreMutex` Win32 `SRWLOCK` Fast Path (`MemoryCore`)

- **Files:**
  - `core/libs/prx/libSceAgcDriver/Unified/include/MemoryCore.hpp` (`CoreMutex`)
  - `core/libs/prx/libSceAgcDriver/Unified/src/MemoryCoreOwned.cpp` (`CoreMutex::lock`, `try_lock`, `unlock`)
- **What Windows does:**
  - Uses native Win32 `SRWLOCK` (`AcquireSRWLockExclusive` / `TryAcquireSRWLockExclusive` / `ReleaseSRWLockExclusive`) instead of MinGW/libstdc++ `std::mutex` to reduce uncontended lock overhead and wait latency on `MemoryCore::mutex`.
- **What Linux does today:**
  - Uses `std::mutex` cleanly in the `#else` branch (`pthread_mutex_t` / futex on glibc/libstdc++, which is already lightweight on Linux — no extra porting required unless futex profiling indicates otherwise).

---

## 2. Diagnostics, Profiling & Telemetry Gaps (Windows-only today)

### 2.1 GPU Fault-Site Hook, Module Symbolization & Thread Names

- **Files:**
  - `core/libs/prx/libSceAgcDriver/Unified/src/FaultSites.cpp` (lines 11–16, 40–55, 65–68)
  - `core/libs/prx/libSceAgcDriver/Unified/src/MemoryCoreOwned.cpp` (lines 20–25, 76–94)
- **What Windows does:**
  - `FaultSites::Install()` hooks `GuestArenaSetGpuFaultSiteHook_nid_no_patch(noteSite)` to capture the faulting instruction pointer (`RIP`) for `[recode-owned-sites]` and `[recode-page-fault]` diagnostics.
  - `FaultSites::Describe()` resolves `module+offset` via `GetModuleHandleExW` + `GetModuleFileNameA`.
  - `MemoryCoreOwned.cpp` logs `GetCurrentThreadId()` and `GetThreadDescription()`.
- **What Linux does today:**
  - `FaultSites::Install()` is a no-op; `FaultSites::Describe()` formats raw hex addresses; `MemoryCoreOwned.cpp` logs `thread = 0` and empty thread name.
- **Linux equivalent needed:**
  - Forward `SIGSEGV` `ucontext_t` PC/RIP into `GuestArenaSetGpuFaultSiteHook_nid_no_patch`.
  - Use `dladdr()` in `FaultSites::Describe()` to resolve `<soname>+<offset>`.
  - Use `syscall(SYS_gettid)` / `gettid()` and `pthread_getname_np(pthread_self(), ...)` in `MemoryCoreOwned.cpp`.

### 2.2 Heap Sampler (`APS5_RECODE_HEAP_SAMPLE`)

- **Files:** `core/libs/prx/libSceAgcDriver/Unified/src/HeapSampler.cpp` (lines 15–19, 81–134, 178–180)
- **What Windows does:**
  - Registers `HostAllocatorSetHooks(&allocated, &released)` at startup when `APS5_RECODE_HEAP_SAMPLE` is set, and walks stack frames inside PE code sections via `VirtualQuery` + DOS/NT headers.
- **What Linux does today:**
  - Stack-frame capture already has an `#else` fallback (`GuestMemory::CaptureCallerOffsets`), but `HostAllocatorSetHooks` registration is guarded by `#ifdef _WIN32` so no allocations are sampled.
- **Linux equivalent needed:**
  - Expose allocator hooks in the Linux host allocator, enable `HostAllocatorSetHooks` registration on Linux, and resolve module-relative offsets via `dl_iterate_phdr`.

### 2.3 Built-in Worker Thread Sampler (`APS5_SAMPLE_LOOP` / `LANE` / `BUILDER` / `NAMED`)

- **Files:** `core/libs/prx/libSceAgcDriver/Execution/src/WorkerSampler.cpp`
- **What Windows does:**
  - Uses `SuspendThread` + `GetThreadContext` from a sampler thread to collect collapsed call stacks for `retime.ps1 -Sample`.
- **Linux equivalent needed:**
  - Signal-based sampling (`tgkill` + `SA_SIGINFO` `ucontext_t` capture) or rely on `perf record -g` externally.

---

## 3. Already Portable / Linux-Implemented in `recode/main`

These recode components already have Linux implementations or are OS-independent:

- **`Protector::Open` & `Protector::protect`** (`Protector.cpp`): Uses `mprotect` with `#if defined(__linux__)` VMA-aware `ENOMEM` range splitting (`linuxQueryVma`).
- **`Protector::RegionKind`, `SectionBacked`, `QueryReadableBatch`** (`Protector.cpp`): Implemented via `linuxQueryVma`.
- **`LabelImports.cpp`**: Coherent Vulkan memory import (`#if defined(_WIN32) || defined(__linux__)`).
- **`BuildBudget.cpp`**: Uses `sysconf(_SC_AVPHYS_PAGES)` and `sysconf(_SC_PAGESIZE)` on non-Windows.
- **`ReadbackAhead.cpp`**: Uses `pthread_getname_np` on non-Windows.
- **SSE4.2 CRC32C Hashing** (`MemoryCore.cpp` `PageHash` / `tryPageHash`, `GuestArena.cpp` `GuestArenaPageHashGuarded_nid_no_patch` / `GuardedPageHashCrc32`, `DrawRecorder.cpp` `digestKnownBytes`): Guarded by `#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))` with `__builtin_cpu_supports("sse4.2")`, which works on both MinGW/Clang on Windows (via SEH-guarded `GuardedPageHashCrc32`) and GCC/Clang on Linux (`PageHash`).
- **`CpuCacheProfile.cpp` (`APS5_RECODE_CPU_CACHE_OPT` / `CACHE_LOCALITY` / `STAGE_PIN` / `NT_UPLOAD` / `SIMD`)**: Probes L1D/L2/L3 cache sizes and L3 domains via `GetLogicalProcessorInformationEx` on Windows and `/sys/devices/system/cpu/cpu0/cache/` + `CpuTopology::SysfsCpuSets` on Linux; CPUID ISA detection (`SSE2`, `AVX2`, `PREFETCHT0`), non-temporal streaming copies, and AVX2 `PageTable` scans (`AllBytesEqual`/`AnyBitSet64`) work on both OSes.
- **Core Recode Pipeline**: Structural key decode, lane replay, record tape/replay, GPU image table (`DeviceTable`/`Directory`), stream memory (`StreamMemory`), grow write faults (`growsFaults`), prefix-max interval scans (`SurfaceTable::StaleOverlappingIn`, `MetadataClears::noteWriteLocked`), and blocking wait queues (`Waits.cpp`).

---

## 4. Building & Verifying on Linux

1. **Unit tests** (36 recode/SRT tests, including `agc_unified_cpu_cache_profile_tests`, `agc_unified_protector`, `agc_unified_host_writes_fast`, `agc_unified_gpu_owned`, `agc_unified_landing_labels`, `agc_unified_readback_ahead`):
   ```bash
   ctest --test-dir <build-dir> -R "^agc_unified|Srt" --output-on-failure
   ```
2. **Repository conventions check** (Conventional Commits, `docs/dev/ENVIRONMENT.md` sync, extension checks):
   ```bash
   python3 tools/check_conventions.py --base upstream/main
   ```
