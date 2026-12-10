# Active Recode Environment Variables — Usage Guide (`recode/main`)

This guide documents the environment variables actively used by the `recode/main` driver configuration (matching `scripts\debug-run.ps1`, `scripts\retime.ps1`, and `scripts\retime-cycle.ps1`), plus the on-by-default and diagnostic switches used during testing and bisection.

For the complete low-level variable reference, see [ENVIRONMENT.md](../dev/ENVIRONMENT.md). For Windows-only paths that still need Linux equivalents, see [LINUX-PORTING.md](LINUX-PORTING.md).

---

## 1. Quick Start (Copy-Paste)

### Windows (PowerShell)
```powershell
# Core recode route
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

# Active optimization switches
$env:APS5_RECODE_STREAM_MEMORY = '1'
$env:APS5_RECODE_RECORD_REPLAY = '1'
$env:APS5_RECODE_FAST_HOST_WRITES = '1'
$env:APS5_RECODE_VECTOR_LOADS = '1'
$env:APS5_RECODE_BLOCKING_WAITS = '1'
$env:APS5_RECODE_GPU_IMAGE_TABLE = '1'
$env:APS5_RECODE_READBACK_AHEAD = '1'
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

export APS5_RECODE_STREAM_MEMORY=1
export APS5_RECODE_RECORD_REPLAY=1
export APS5_RECODE_FAST_HOST_WRITES=1
export APS5_RECODE_VECTOR_LOADS=1
export APS5_RECODE_BLOCKING_WAITS=1
export APS5_RECODE_GPU_IMAGE_TABLE=1
export APS5_RECODE_READBACK_AHEAD=1
```

*(Note: on Linux today, `APS5_RECODE_FAST_HOST_WRITES=1` falls back to `prepareGuestHostWrite` until the `GuestArenaSetGpuHostWriteFastHook_nid_no_patch` / `WindowsMappings` equivalent is ported.)*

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

## 3. Active Optimization Switches

These are the `retime-cycle.ps1` `all-on` switches layered on top of the core route:

| Variable | Value | What it does |
|---|---|---|
| `APS5_RECODE_STREAM_MEMORY` | `1` | Promotes hot CPU-written streaming buffers to direct host-visible/streaming copies instead of write-faulting every lap. |
| `APS5_RECODE_RECORD_REPLAY` | `1` | Enables lane structural-key replay and record-tape replay/emit (`RecordPlans`), skipping full resolve/record on repeated draws and dispatches. |
| `APS5_RECODE_FAST_HOST_WRITES` | `1` | Uses lock-free/fast host-write preparation (`tryPrepareGuestHostWrite`, Windows-only today) before HLE guest memory writes. |
| `APS5_RECODE_VECTOR_LOADS` | `1` | Enables vectorized/batched guest buffer and descriptor loading. |
| `APS5_RECODE_BLOCKING_WAITS` | `1` | Uses blocking condition waits on worker queues (`Waits.cpp`) instead of spinning. |
| `APS5_RECODE_GPU_IMAGE_TABLE` | `1` | Enables the GPU-resident image descriptor table (`DeviceTable`/`Directory`) so image descriptors resolve on the GPU instead of rebinding on the CPU. |
| `APS5_RECODE_READBACK_AHEAD` | `1` | Prefetches/reads back GPU-written pages ahead of CPU consumption (`ReadbackAhead`). |

---

## 4. On-by-Default Switches (`=0` to Disable for Bisection)

These optimizations are enabled by default in `recode/main`; set any of them to `0` (or the listed override) to isolate regressions:

| Variable | Default | Override | What it does |
|---|---|---|---|
| `APS5_RECODE_GROW_FAULTS` | `on` | `0` | Opens the rest of a 64 KiB chunk (or up to 1 MiB sampled-image source) on a write fault next to an already-hashed page. **Set `0` for Age of Mythology** (stops submitting after frame 1 with it on). |
| `APS5_RECODE_GPU_IMAGE_TABLE_STAGES` | `compute` | `all` | Controls which shader stages use the GPU image table (`compute` is default; `all` opts graphics stages back in). |
| `APS5_RECODE_GPU_IMAGE_FRAME_RING` | `on` | `0` | Frame-paced miss ring for GPU image table lookups. |
| `APS5_RECODE_GPU_IMAGE_COALESCE` | `on` | `0` | Coalesces GPU image table updates and narrows publication barriers. |
| `APS5_RECODE_PRECISE_TAPE_CHECKS` | `on` | `0` | Uses `StaleOverlappingIn`/`GpuNewerOverlappingIn`/`Overlapping` for record tape checks and allows `Indirect::Prepatched`. |
| `APS5_RECODE_FAST_DIGEST` | `on` | `0` | Uses SSE4.2 CRC32C (`digestKnownBytes`) + lazy `guardStream`. |
| `APS5_RECODE_FAST_CHANGELOG` | `on` | `0` | Uses non-RMW `ChangeLog::noteBucket` seqlock + 16-entry `recent` scan. |
| `APS5_RECODE_STREAM_IDLE_DEMOTE` | `on` | `0` | Demotes idle stream-memory regions after 64 quiet frames (`StreamIdleMinBytes` 64 KiB floor). |
| `APS5_RECODE_STREAM_CONSUME_ON_DEMAND` | `on` | `0` | Gates `consumeOnLane` on active `StreamMemory` regions (`AnyStream()`). |
| `APS5_RECODE_RECORD_PLANS_BY_CONTENT` | `on` | `0` | Keys record tape plans by run structural-key content instead of run ordinal. |
| `APS5_RECODE_STREAM_FINAL_REFUSAL` | `on` | `0` | Skips stream-memory checks while no region is promoted or a candidate. |
| `APS5_RECODE_GPU_IMAGE_PREPARE_ONCE` | `on` | `0` | Deduplicates `DeviceTable::Prepare` / `Directory::Bind` work per batch/change. |

---

## 5. Opt-In & Diagnostic / Telemetry Switches

| Variable | Example Value | What it does |
|---|---|---|
| `APS5_RECODE_HEAP_PIPELINE_LIBRARY` | `1` | Opt-in independent-sets split for heap pipeline libraries (can change cold pipeline build behavior). |
| `APS5_TRACE_SUMMARY_EVERY` | `10` | Prints `[recode-stages]`, `[recode-frame]`, and `[recode-replay]` summaries every `N` seconds. |
| `APS5_RECODE_DOWNGRADES` | `10` | Prints the per-program downgrade/refusal table every `N` seconds. |
| `APS5_RECODE_REPLAY_VERIFY` | `30` | Verifies every `N`-th replayed operation against the full path (`record-replay-mismatch` / `record-emit-mismatch`). |
| `APS5_RECODE_HEAP_SAMPLE` | `C:\path\heap.txt` | Samples `operator new` allocations and prints `[recode-heap-sample]` (Windows-only today). |
| `APS5_SAMPLE_LOOP` / `LANE` / `BUILDER` / `NAMED` | `<stem>.stacks` | Built-in worker thread collapsed stack sampling (Windows-only today; used by `retime.ps1 -Sample`). |
