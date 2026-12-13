# Active Recode Environment Variables — Usage Guide (`recode/main`)

This guide documents the environment variables actively used by the `recode/main` driver configuration (matching `scripts\debug-run.ps1`, `scripts\retime.ps1`, and `scripts\retime-cycle.ps1`), plus the on-by-default performance switches (`=0` to disable for bisection) and diagnostic switches.

For the complete low-level variable reference, see [ENVIRONMENT.md](../dev/ENVIRONMENT.md). For Windows-only paths that still need Linux equivalents, see [LINUX-PORTING.md](LINUX-PORTING.md).

---

## 1. Quick Start (Copy-Paste)

All 7 performance optimization switches (`STREAM_MEMORY`, `RECORD_REPLAY`, `FAST_HOST_WRITES`, `VECTOR_LOADS`, `BLOCKING_WAITS`, `GPU_IMAGE_TABLE`, `READBACK_AHEAD`) and Cycle 2–7 improvements are now **ON by default** on `recode/main`, so you only need the core route variables:

### Windows (PowerShell)
```powershell
$env:APS5_RECODE_DRAW = 'record'
$env:APS5_RECODE_DISPATCH = 'all'
$env:APS5_RECODE_IMAGES = '1'
$env:APS5_RECODE_MEMORY = 'draws'
$env:APS5_RECODE_PROOF = '1'
$env:APS5_RECODE_RECORD = '1'
$env:APS5_RECODE_TABLES = '1'
$env:APS5_RECODE_MIRROR_WRITES = '1'
$env:APS5_RECODE_EXISTING_PATH = 'drop'
$env:APS5_RECODE_MIRROR_WINDOW_GIB = '512'
```

### Linux (bash / zsh)
```bash
export APS5_RECODE_DRAW=record
export APS5_RECODE_DISPATCH=all
export APS5_RECODE_IMAGES=1
export APS5_RECODE_MEMORY=draws
export APS5_RECODE_PROOF=1
export APS5_RECODE_RECORD=1
export APS5_RECODE_TABLES=1
export APS5_RECODE_MIRROR_WRITES=1
export APS5_RECODE_EXISTING_PATH=drop
export APS5_RECODE_MIRROR_WINDOW_GIB=512
```

*(Note: on Linux today, `APS5_RECODE_FAST_HOST_WRITES` falls back to `prepareGuestHostWrite` until the `GuestArenaSetGpuHostWriteFastHook_nid_no_patch` / `WindowsMappings` equivalent is ported.)*

---

## 2. Core Route Variables

| Variable | Value | What it does |
|---|---|---|
| `APS5_RECODE_DRAW` | `record` | Routes draw calls through the unified recode draw recorder instead of the legacy graphics path. |
| `APS5_RECODE_DISPATCH` | `all` | Routes both compute dispatches and graphics draws (`compute` for compute-only; `0` / `APS5_RECODE_ROUTE=0` disables recode). |
| `APS5_RECODE_IMAGES` | `1` | Enables unified surface/image tracking (`SurfaceTable`). |
| `APS5_RECODE_MEMORY` | `draws` | Enables unified memory residency & dirty tracking for draws and dispatches. |
| `APS5_RECODE_PROOF` | `1` | Enables unified proof/read-list gating for recorded operations. |
| `APS5_RECODE_RECORD` | `1` | Enables the async record thread & command-buffer encoder. |
| `APS5_RECODE_TABLES` | `1` | Enables unified image/buffer descriptor table mirroring (`TableMirror`). |
| `APS5_RECODE_MIRROR_WRITES` | `1` | Mirrors GPU-written buffers/surfaces back to the GPU mirror; required for full-route correctness. |
| `APS5_RECODE_EXISTING_PATH` | `drop` | Action when an operation cannot be recorded (`abort` default stops with `[recode-fatal]`, `log` logs once and falls back, `drop` skips pipelined draws cleanly without falling back to the legacy path, `allow` silently falls back). |
| `APS5_RECODE_MIRROR_WINDOW_GIB` | `512` | Caps the sparse mirror virtual address window in GiB (helps avoid oversized sparse allocations on Windows). |

---

## 3. On-by-Default Performance Switches (`=0` to Disable for Bisection)

All of these are **enabled by default** on `recode/main`. Set any of them to `0` (or the listed override) to isolate regressions:

| Variable | Default | Override | What it does |
|---|---|---|---|
| `APS5_RECODE_STREAM_MEMORY` | `on` | `0` (`census` counts only) | Promotes hot CPU-written streaming buffers to direct host-visible/streaming copies instead of write-faulting every lap. |
| `APS5_RECODE_RECORD_REPLAY` | `on` | `0` | Enables lane structural-key replay and record-tape replay/emit (`RecordPlans`), skipping full resolve/record on repeated draws and dispatches. |
| `APS5_RECODE_FAST_HOST_WRITES` | `on` | `0` | Uses lock-free/fast host-write preparation (`tryPrepareGuestHostWrite`, Windows-only today) before HLE guest memory writes. |
| `APS5_RECODE_VECTOR_LOADS` | `on` | `0` | Enables vectorized/batched guest buffer and descriptor loading. |
| `APS5_RECODE_BLOCKING_WAITS` | `on` | `0` | Uses blocking condition waits on worker queues (`Waits.cpp`) instead of spinning. |
| `APS5_RECODE_GPU_IMAGE_TABLE` | `on` | `0` | Enables the GPU-resident image descriptor table (`DeviceTable`/`Directory`) so image descriptors resolve on the GPU instead of rebinding on the CPU. |
| `APS5_RECODE_GPU_IMAGE_TABLE_STAGES` | `compute` | `all` | Controls which shader stages use the GPU image table (`compute` is default; `all` opts graphics stages back in). |
| `APS5_RECODE_READBACK_AHEAD` | `on` | `0` | Prefetches/reads back GPU-written pages ahead of CPU consumption (`ReadbackAhead`). |
| `APS5_RECODE_GROW_FAULTS` | `on` | `0` | Opens the rest of a 64 KiB chunk (or up to 1 MiB sampled-image source) on a write fault next to an already-hashed page. **Set `0` for Age of Mythology** (stops submitting after frame 1 with it on). |
| `APS5_RECODE_GPU_IMAGE_FRAME_RING` | `on` | `0` | Frame-paced miss ring for GPU image table lookups. |
| `APS5_RECODE_GPU_IMAGE_COALESCE` | `on` | `0` | Coalesces GPU image table updates and narrows publication barriers. |
| `APS5_RECODE_PRECISE_TAPE_CHECKS` | `on` | `0` | Uses `StaleOverlappingIn`/`GpuNewerOverlappingIn`/`Overlapping` for record tape checks and allows `Indirect::Prepatched`. |
| `APS5_RECODE_FAST_DIGEST` | `on` | `0` | Uses SSE4.2 CRC32C (`digestKnownBytes`) + lazy `guardStream`. |
| `APS5_RECODE_FAST_CHANGELOG` | `on` | `0` | Uses non-RMW `ChangeLog::noteBucket` seqlock + 16-entry `recent` scan. |
| `APS5_RECODE_CPU_CACHE_OPT` | `on` | `0` | Master switch for runtime CPU cache & ISA capability probe (`[recode-cpu-cache]`). |
| `APS5_RECODE_CACHE_LOCALITY` | `on` | `0` | L3-proportional `LanePlans` budget, 64 B atomic alignment, and `PREFETCHT0` command emit prefetch. |
| `APS5_RECODE_STAGE_PIN` | `on` | `0` | Adaptive pinning of `rc record`, `rc lane 0`, and `rc encoder` onto distinct physical cores in the largest L3 domain (`>= 6` physical cores). |
| `APS5_RECODE_NT_UPLOAD` | `on` | `0` | Runtime-dispatched non-temporal (`AVX2`/`SSE2`) staging buffer uploads above the L2/L3 threshold. |
| `APS5_RECODE_SIMD` | `on` | `0` | Runtime-dispatched AVX2 SIMD scans (`AllBytesEqual`, `AnyBitSet64`) in `PageTable`. |
| `APS5_RECODE_WRITE_WATCH` | `on` | `0` | Windows `MEM_WRITE_WATCH` (`GetWriteWatch`) dirty tracking in `MemoryCore` instead of `VirtualProtect` page-fault storms on private guest pages. |
| `APS5_RECODE_INLINE_READBACK` | `on` | `0` | Record mirror-to-staging readback copies inline at batch end (`OnBeforeSubmit`) instead of a post-batch `settleQueue` submit+fence wait. |
| `APS5_RECODE_ENCODER_SUBMIT` | `on` | `0` | Queues command buffer begins, ends, and queue submissions into the `CommandEncoder` ring when the encoder thread is active instead of draining on `rc record`. |
| `APS5_RECODE_STREAM_IDLE_DEMOTE` | `on` | `0` | Demotes idle stream-memory regions after 32 quiet frames (`StreamIdleMinBytes` 4 MiB floor). |
| `APS5_RECODE_STREAM_CONSUME_ON_DEMAND` | `on` | `0` | Gates `consumeOnLane` on active `StreamMemory` regions (`AnyStream()`). |
| `APS5_RECODE_RECORD_PLANS_BY_CONTENT` | `on` | `0` | Keys record tape plans by run structural-key content instead of run ordinal. |
| `APS5_RECODE_STREAM_FINAL_REFUSAL` | `on` | `0` | Skips stream-memory checks while no region is promoted or a candidate. |
| `APS5_RECODE_GPU_IMAGE_PREPARE_ONCE` | `on` | `0` | Deduplicates `DeviceTable::Prepare` / `Directory::Bind` work per batch/change. |
| `APS5_RECODE_NO_UNCHANGED_OPEN` | `off` (feature `on`) | presence | Disables keeping repeatedly unchanged GPU-owned fault pages open (`unchangedOpen`) for diff landing instead of `PAGE_NOACCESS`. |
| `APS5_RECODE_SUBPAGE_UNCHANGED_OPEN` | `on` | `0` | Tracks 64-byte faulted cachelines for `unchangedOpen` promotion/revocation (`0` reverts to whole-4 KiB-page checks). |
| `APS5_RECODE_LOAD_OP_CLEAR` | `on` | `0` | Fuses dynamic rendering color (`startCleared`) and depth/stencil clears into `VK_ATTACHMENT_LOAD_OP_CLEAR` (`0` uses standalone clear commands). |
| `APS5_RECODE_READBACK_AHEAD_SYNC` | `off` | presence | Restores synchronous `settleQueue` `ReadbackAhead::BeforeRelease` before label/flip releases (off by default; learned `ReadbackAhead` blocks and hot pages land inline at batch end via `RecordInlineReadBack`). |
| `APS5_RECODE_HEAP_PIPELINE_LIBRARY` | `on` | `0` | Enables `VK_EXT_graphics_pipeline_library` independent-sets linking for heap draw pipelines (with matching gap layouts for sets 2 and 3). |
| `APS5_RECODE_FUSED_FMA` | `on` (recode) | `0` | Uses native fused `GLSLstd450Fma` on NVIDIA/AMD proprietary drivers for `v_fma_mix` (`FPInterpolate`) fast path instead of split two-sum emulation. |
| `APS5_SHADER_EXACT_FP` | `off` (fast math `on`) | `1` | Disables `fastMath` SPIR-V codegen (`NoContraction` omission, `NMin`/`NMax`, native `Exp2`/`Log2`/`Sin`/`Cos`, HW FTZ, native f16 pack/unpack, inline Mirror `bda_lookup`). |
| `APS5_RECODE_TRACK_BDA_WRITES` | `off` (elision `on`) | `1` | Restores per-write device-scope `note_bda_write` atomics in Mirror-mode BDA stores/atomics (disabled by default when Mirror mode is active). |
| `APS5_RECODE_TABLE_READ_LISTS` | `off` | `1` | Experimental opt-in for Table-Aware `ReadLists` (`Role::TableSource`) on quiet CPU tables (`APS5_RECODE_NO_TABLE_READ_LISTS` overrides off). |
| `APS5_RECODE_TABLE_MAP_DELTA` | `off` | `1` | Experimental opt-in for persistent per-lineage GPU `TableMaps` delta patching via ring `vkCmdCopyBuffer`. |
| `APS5_RECODE_COMPUTE_EPOCH_OVERLAP` | `off` | `1` | Experimental opt-in to overlap buffer accesses of consecutive compute dispatches on the same guest queue within the same guest PM4 barrier epoch (off by default: intra-epoch buffer hazards can hang async compute shaders). |
| `APS5_RECODE_PENDING_GHOSTS` | `off` | `1` | Opt-in: defers write-only/partial-overlap/cleared-shape surface write-backs into a bounded live ghost queue (`<= 48` / `<= 384 MiB`), dropping clobbered ghosts and materializing surviving intervals via `SurfaceDetiler::WriteBackRanges` only if needed. Default off because frequent unattributed BDA flushes regressed compute dispatch CPU time. |
| `APS5_RECODE_INTERPROC_WRITE_ONLY` | `on` | `0` | Interprocedural helper and known-anchor fallback analysis in `SpirvAnalyzeKnownBuffers` / `SpirvKnownBufferWriteOnlyMask` to detect write-only buffers and unattributed BDA stores. |
| `APS5_RECODE_LAND_STAGED_AFTER_BATCH` | `off` | `1` | Experimental opt-in for eager `LandStagedPages` callbacks on the batch-reap thread. |
| `APS5_RECODE_DEPTH_OPTIMAL_LAYOUT` | `on` | `0` | Transitions `DepthRecord` images between `DEPTH_STENCIL_ATTACHMENT_OPTIMAL` / `DEPTH_STENCIL_READ_ONLY_OPTIMAL` / `TRANSFER_*_OPTIMAL` under dynamic rendering so hardware HTILE stays active. |
| `APS5_RECODE_COLOR_OPTIMAL_LAYOUT` | `on` | `0` | Creates non-storage color surfaces without `VK_IMAGE_USAGE_STORAGE_BIT` and with narrow `VkImageFormatListCreateInfo`, using `COLOR_ATTACHMENT_OPTIMAL` / `SHADER_READ_ONLY_OPTIMAL` / `TRANSFER_*_OPTIMAL` (with lazy promotion to storage/mutable) so hardware DCC stays active. |
| `APS5_RECODE_OPTIMAL_METADATA_CLEARS` | `on` | `0` | Applies DCC and CMASK fast clears to non-storage color targets via fullscreen-triangle graphics passes in `COLOR_ATTACHMENT_OPTIMAL` without promoting targets to storage/mutable. |

---

## 4. Opt-In & Diagnostic / Telemetry Switches

| Variable | Example Value | What it does |
|---|---|---|
| `APS5_RECODE_INDIRECT_COUNT_GUARD` | `1` | Opt-in GPU indirect draw count guard (`> 2^24` elements x instances clamped to 0 instances); off by default (`APS5_RECODE_NO_INDIRECT_COUNT_GUARD` also disables). |
| `APS5_RECODE_WAIT_SUBMIT_US` | `8000` | Microseconds between open-batch submits triggered by non-urgent label stores or parked waits (`0`/unset keeps `8000`). |
| `APS5_RECODE_URGENT_LABEL_DEADLINE_US` | `250` | Microseconds before `keepRecorderMoving()` submits an open batch with a pending urgent EOP interrupt completion (`0`/unset keeps `250`). |
| `APS5_RECODE_LABEL_DEADLINE_US` | `3000` | Microseconds before `keepRecorderMoving()` submits an open batch with a pending non-urgent completion label (`0`/unset keeps `3000`). |
| `APS5_RECODE_PASS_LABEL_DEADLINE_US` | `8000` | Microseconds `keepRecorderMoving()` defers a non-urgent pending-label submit while a render pass is open (`0`/unset keeps `8000`). |
| `APS5_RECODE_IDLE_SUBMIT_US` | `1500` | Microseconds `settleIdle()` defers submitting an open batch when no urgent EOP interrupt is pending (`0`/unset keeps `1500`). |
| `APS5_RECODE_POOL_WORKERS` | `4` | Builder pool worker thread count (`1–16`). |
| `APS5_RECODE_PENDING_LIMIT` | `24` | Maximum unfinished pooled builds per queue before the resolve lane waits. |
| `APS5_RECODE_PARKED_RECORDS` / `PARKED_MIB` | `256` / `384` | Caps unused parked retired device images by record count and total MiB (lowered from `512` / `1024`). |
| `APS5_RECODE_MIRROR_IDLE_FRAMES` | `180` | Idle frames before an untouched 2 MiB mirror granule is unbound (lowered from `300`). |
| `APS5_RECODE_SPLIT_TIMERS` | `1` | Opt-in fine-grained per-substage `steady_clock` timers inside `DrawRecorder` hot loops (off by default). |
| `APS5_RECODE_INDIRECT_GROUP_COUNTS` | `1` | Opt-in GPU readback of indirect dispatch group counts when `APS5_RECODE_DOWNGRADES` is active (off by default to avoid per-dispatch GPU drains). |
| `APS5_TRACE_SUMMARY_EVERY` | `10` | Prints `[recode-stages]`, `[recode-frame]`, and `[recode-replay]` summaries every `N` seconds. |
| `APS5_RECODE_DOWNGRADES` | `10` | Prints the per-program downgrade/refusal table every `N` seconds. |
| `APS5_RECODE_REPLAY_VERIFY` | `30` | Verifies every `N`-th replayed operation against the full path (`record-replay-mismatch` / `record-emit-mismatch`). |
| `APS5_RECODE_HEAP_SAMPLE` | `C:\path\heap.txt` | Samples `operator new` allocations and prints `[recode-heap-sample]` (Windows-only today). |
| `APS5_SAMPLE_LOOP` / `LANE` / `BUILDER` / `NAMED` | `<stem>.stacks` | Built-in worker thread collapsed stack sampling (Windows-only today; used by `retime.ps1 -Sample`). |
