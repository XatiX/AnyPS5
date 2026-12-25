# Unified GPU core (the recode): build guide, revision 4

Written 2026-12-09 for an agent that picks up the recode of AnyPS5's GPU driver with no memory of
earlier sessions, and for the user. It says what the finished core looks like, why, and what to
build next. It is the authority on what to build and in what order; `CLAUDE.md` in this folder
holds the working instructions and the current state. A copy is published in the repository at
`docs\recode\RECODE.md`; update it whenever this file changes.

Everything written before 2026-12-09 is in `archive\` and is read only to check whether an idea
was tried: revision 3 (`archive\notes\RECODE-rev3.md`), the cost breakdown and the ledger of every
finding and rejected idea (`archive\notes\core-review\00-cost-breakdown.md` to `04`), the design
notes cited below, the old handoff and the picture-fault log.

**What revision 4 changes, in one paragraph.** Revision 3 built a correct core in which every
operation of every frame is resolved, captured and recorded from scratch, with memory checked page
by page for each operation. At the 007 beach that costs about 65 us of our CPU per operation over
four stages (lane 12, builders 23, commit 5, record 25), 1,900 operations a frame, and the game
spends 38 ms of each 57 ms frame waiting for the fences our chain releases. No single stage can be
cut far enough on its own: the frame only moves when lane, builders, record and GPU all drop. The
frame is the same program every frame with new data (98 % of operations repeat their structure), so
revision 4 runs a repeated frame by **replay**: the lane recognises an operation by its structure
and reuses what was resolved before, the record thread replays whole runs, and the per-frame data
the CPU writes (**stream memory**) reaches the GPU only as copies of the ranges operations
reference, never through page tracking or the mirror. GPU time and our work on the game's threads
are two further tracks with their own budgets.

**After cycle 1 (2026-12-10).** Cycle 1 built the replay core, stream memory and the work on the
game's threads behind switches (6.0). With all of them on, the beach runs clean but slower: 63.7 ms
a frame against 56.2 ms with all off. The replay core pays its costs and rarely hits (the lane
replays 3.3 % of operations, the record tape fully hits 0.3 % of draws and 1.3 % of dispatches), and
no stream region qualifies. Cycle 2 (6.1) makes the replay core hit.

## 0. How to use this file

### 0.1 Reading order and the work cycle

1. Read `CLAUDE.md` in this folder (rules, commands, tools, the current state), then this file.
2. Work in cycles (user, 2026-12-09: "full codebase change > test > fix > retime > replan", in
   place of a timing test per change; decision 21):
   1. **Change.** Build every part of the current cycle (section 6.1) across the codebase in the
      order given there, each part behind its own switch with an `ENVIRONMENT.md` row, with unit
      tests (`tests\Unified*.cpp`) and the `agc_unified` ctest selection passing. Before changing
      code, read the section of 4 the part names and confirm the code still looks as described.
      Commit in small pieces. No game runs in this phase, except a short smoke run when a part
      cannot be tested without the game.
   2. **Test.** All switches of the cycle on: builds, the full `agc_unified` selection, then each
      title to its scene with the downgrade report (`debug-run.ps1`, strict mode): fatal lines,
      downgrades, the picture against its reference, replay verification mismatches.
   3. **Fix** what the test found, until the 007 beach and every title that reached its scene
      before run clean. To find which part a fault belongs to, turn the cycle's switches off one at
      a time. Fix before timing.
   4. **Retime.** The 007 beach, two runs per side (cycle on against off), read the second: frame
      time with render size, every stage counter against its target in 6.4, per-thread CPU, GPU
      time per program. Then the other titles once each.
   5. **Replan.** Write the numbers into section 10 and the state into `CLAUDE.md`; change
      sections 4 to 6 where the numbers show the design is wrong; choose the next cycle by
      measured frame-time impact, write it into 6.1, and start it.
3. Work that cannot be recorded stops the game with `[recode-fatal]`; every new quiet fallback
   gets a downgrade kind (`Unified\src\Downgrades.cpp`).
4. Report at the end of each cycle: what was built, tests, the retime table, and what was not run.

### 0.2 Rules that shape the work (all from the user)

- **No old path at all (2026-11-24).** Nothing on the route is served by the existing driver or
  its caches. A use found is a missing design step: write it here and build it.
- **No fallback to the old path (2026-11-21).** Work that cannot be recorded stops the game with
  `[recode-fatal]`.
- **Its own core (2026-11-21).** The new path depends on nothing outside its own code. Kyty is not
  run, read or cloned; `rewrite/direct` may be read through git.
- **No arbitrary gates (2026-11-18).** Targets are things to report against, never holds.
- **Large redesigns allowed for 60 fps (2026-12-07); the design with the lowest end-state frame
  time wins regardless of effort, small wins only on the side (2026-12-08).**
- **Native output resolution.** The 4K output stays; `APS5_OUTPUT_RESOLUTION` only by hand, never
  as a fix.
- **Default build identical to upstream.** `ANYPS5_GPU_BACKEND` unset builds what upstream builds.
  Linux keeps compiling: platform code behind `_WIN32` with a working or stub Linux side.
- **Ask the user before:** anything outward-facing (an upstream pull request, a post), a change to
  a target, and anything that deletes data outside `C:\Games\PS5\Recode`.

### 0.3 Words used in this file

| Word | Meaning |
|---|---|
| Guest | The PS5 title and its memory. Host: this PC and the emulator. |
| Old path | Upstream's own driver code (`Execution\`, `Graphics\`) and its caches. |
| Operation | One decoded draw, dispatch, label store, wait, copy, fill or flip. |
| Program hash | Stable id of a guest shader (its instruction words without literals). |
| T#, S#, V# | The console's texture, sampler and buffer descriptors: a few words of guest memory. |
| Label, fence | A value the GPU stores into guest memory when it reaches a point in the stream; the title waits on it to learn that GPU work is done. |
| Mirror | One sparse device buffer whose offset equals the guest address; the device copy of guest buffers. |
| Lane | The thread of one guest queue that decodes and resolves its operations. |
| Builders, commit | The pool threads that capture and build programs for an operation, and the thread that hands finished builds to record in order. |
| Record | The one thread that turns operations into Vulkan work for all queues, in guest order. |
| Structural key | Hash of an operation's packets and the registers it depends on, without its data words. |
| Data words, patch | The words of an operation that change frame to frame: user-data words holding addresses, draw parameters, argument addresses. The patch is one operation's data words. |
| Run | The operations of one queue between two sync points (a wait, a label store, a flip, an operation whose inputs the GPU wrote and the CPU must read). |
| Plan | What replay reuses for one structural key: programs, pipeline, binding layout, read list, image roles, record decisions. |
| Read list | A stage's compiled capture: which words to read, at which offsets from which pointer words, and which of them are addresses (patched) and which are key words (must match). |
| Stream memory | Guest memory the game rewrites every frame and the GPU reads only through ranges the CPU resolves. Never protected; reaches the GPU as copies. |
| Tracked memory | Every other CPU-written guest memory the GPU reads: write faults, uploads at submission boundaries. |
| Image record | The core's own image for a guest memory range and shape (`Unified\Images`). |
| Batch, serial | One host submission of recorded work, and its number. |

## 1. Goal

One GPU backend for AnyPS5 that runs the test titles at 60 fps (16.7 ms) or the game's own cap
(user, 2026-11-29; no frame limit set by hand) on machine A (RTX 5080, Ryzen 7 9800X3D,
3840x2160) at native resolution. Titles: Ghost of Yōtei (`yotei`), 007 First Light (`007`), Age
of Mythology: Retold (`aom`), LEGO Builder's Journey (`lego`), FF Resonance (`ff`).

- **Current priority: 007 First Light at the in-game beach save** (user, 2026-12-06: fps and
  picture; reference picture `runs\007\beach-ref.png`). It is 57 ms a frame today.
- Memory: at most 16 GiB of commit plus VRAM per title (decision 12).
- Upscaling and frame generation do not count toward a target.

Budget for one 16.7 ms frame at the 007 beach (1,900 operations), the targets of section 6.4:

| Where | Budget a frame | Today (r1719) |
|---|---|---|
| Game's render thread: game work plus our HLE | 10 ms (game 6.7 + ours 3) | 6.7 + 12 ms |
| Game's render thread waiting for our fences | under 5 ms | 37.7 ms |
| Lane | 6 ms (2.5 us an operation) | 23 ms CPU, 59-66 ms with waits |
| Builders | misses only, 6 ms in total | 2 x 22 ms |
| Record thread | 8 ms (2 us an operation + 10 us a run) | 48 ms |
| GPU | 14 ms | 19 ms |

## 2. Facts the design rests on

### 2.1 The console and this PC

| On the PS5 | On machine A | What the core does |
|---|---|---|
| One memory shared by CPU and GPU; the GPU reads and writes guest memory in place. | A discrete GPU with its own 15.6 GiB behind PCIe; a shader reading host memory is about 3.6 times slower than reading device memory (164 against 45 ms of draws). | A device mirror of buffer memory, image records for images, copies only when the other side reads (4.3). |
| A draw is a few register writes; titles issue thousands a frame and repeat the same frame structure every frame. | Every host operation costs emulator CPU and Vulkan driver time. | Replay of repeated operations (4.2, 4.4). |
| Shaders reach resources through pointers in scalar registers and read T#, S#, V# from guest memory. | Vulkan wants modules, pipelines and bound resources. | One recompiler, one module per program; descriptors resolved on the CPU through read lists, or read by the shader where the GPU wrote them (4.5). |
| The title learns that GPU work is done from a label, an end-of-pipe event or a flip, and only then reads results or reuses memory. | The host GPU finishes later than the emulator decodes. | Completions released in stream order after the results have landed (4.7). |
| Titles choose their render size from the GPU time they measure. | A faster emulator can change the render size. | Every timing carries the render size (`extent=` in the BENCH line). |
| Textures lie tiled in guest memory; compression data (HTILE, DCC, CMASK) is visible to the title. | Vulkan images are opaque. | Image records, detile kernels, compression data derived from the record. |
| Guest code may use 128 bytes below the stack pointer. | Windows pushes an exception frame onto the faulting thread's stack. | Titles are relinked with `--frame-red-zone` (mark `APS5RZ01`); only then are page faults used. |
| 8 cores, 16 threads (Zen 2); titles pin their threads. | 8 cores, 16 threads (9800X3D), about twice as fast per thread. | About three busy emulator threads fit beside the title's own; no emulator thread spins when idle. |

Machine A: device-local host-visible memory exists but the sparse mirror cannot use it
(C1a, section 10), so CPU reads of the mirror are GPU copies (about 41 us for 4 KiB).

### 2.2 The 007 beach on revision 3 (r1719, 2026-12-09)

57 ms a frame (174-175 frames per 10 s), GPU 33.7 % busy, about 1,900 operations a frame (about
1,330 draws, 570 dispatches) in 43 submissions and about 372 runs.

- **The game waits for us.** Its render thread is 89-91 % busy: 6.7 ms of game code, 12 ms of our
  HLE on its thread, and 37.7 ms spinning on two fences, half at the frame start (two frames in
  flight) and half in the middle of the frame (game loops at `FirstLight007.exe+0x15b7fe0` and
  `+0x17b87a0`). Our labels are written only after the GPU has finished the batch and its landings
  (`RecordLoop.cpp` `storeBytes`), so the waits are the latency of our whole chain.
- **The chain.** Lane (one per queue; 23 ms of CPU, but 59-66 ms elapsed because it waits for its
  two builders at 8 pending builds and for its own record), builders (about 22 ms each; a capture
  miss costs 60-65 us against 3.8 us for a hit, about 1,050 misses a frame, 85 % of them caused by
  per-frame pointer words), commit (about 9 ms), record (one thread for all five queues, about
  48 ms of CPU, 21 us an operation in its stage counter), encoder (about 7 ms of Vulkan calls),
  GPU (about 19 ms), landing and release (1-2 ms after record). Timeline (r1714-tl-a): the game
  submits a frame over 53 ms, the lane reaches the flip 36.6 ms later, record 24.1 ms after the
  lane, release 1.8 ms after record.
- **Memory.** 796 write faults a frame and 20.9 ms of fault handling, 1.5 ms of it on the render
  thread and the rest on other game threads, off the frame's path (W1 to W3, 30 Nov: fault and
  consume time on game threads held no frame). Lock and protect calls explain 4.8 ms; 31 of the
  faults are on GPU-owned pages and probably account for most of the other 16 ms. About 1,850
  CPU-dirty pages (7 MiB) a frame, mostly in 2 MiB rings the game rewrites every frame. The
  consume costs 3.9 ms a frame on the game's submit thread and about 12 % of the record thread.
- **Record has a flat profile** (r1715): draws 20.5 %, dispatches 12 %, consume 12 %, known
  buffers 12 %, deferred images 7.1 %, table images 4.5 %, shape hand-overs 4 %, change notes
  2.9 %, uploads 2.7 %, surface drains 2.5 %. Nothing in it is worth more than a few ms alone.
- **Repetition.** 98 % of operations repeat their structure (r1653-sega). Record plans repeat for
  86-90 % of draws when target addresses are left out of the key and for 75 % of dispatches
  (r1697-r1699); the rest change images.

What failed, and why it shapes this design (details in `archive\notes\core-review\04-findings-ledger.md`):
- Tuning one stage moved the bottleneck, not the frame: builder-driven commits and a commit
  thread (r1627 to r1633: the lane moved its wait to record), late-bound known buffers (r1685, no
  gain), the record tape's run consume (r1717: consume down, prologue up, frames unchanged). Four
  builders crash at the beach load (r1543). Parallel record was not built: 65-70 % of record is
  ordered state work, and queue 0 is 85 % of it (r1641).
- Per-frame data through the mirror shows stale bytes: W3 (open streaming pages compared once a
  frame, FF lost fires and characters) and P1 (GPU fetch of known buffers, picture black). The
  bytes of later submissions reach the mirror a frame late. Hashing every busy page at every
  consume doubles record (r1684).
- Capture shortcuts that kept the capture's own machinery did not pay (r1646-r1649 position memo,
  single-source tape path, binding-keyed memo).

## 3. Principles

1. One path. A title runs on the new core or on an existing backend, chosen per title.
2. **Do once per structure what does not change per frame.** Work an operation repeats every frame
   with the same result belongs in its plan; per frame, only the data words and the bytes behind
   them are processed.
3. **Per-frame CPU data never goes through page tracking.** Stream memory reaches the GPU as copies
   of the ranges operations reference, taken when record reaches the run.
4. Memory checks happen once per run or per submission, never once per operation.
5. What the CPU can know about an operation is resolved on the CPU and baked into data. A word the
   GPU wrote is read by the shader and never enters a key, a template or a memo.
6. Shaders read and write device-local memory only.
7. A GPU result stays on the GPU until the CPU reads it; predicted reads land before the fence
   that vouches for them.
8. A completion the guest can see is released in stream order, after the GPU results it vouches
   for have landed.
9. No shared lock on the path of an operation or a guest fault; stages talk through single-writer
   queues. No thread spins while idle.
10. Every stage has a cost target per operation and a counter that reports it; a cycle is judged
    at its retime, stage by stage and by the frame.
11. A timing without the render size the title chose is not a measurement.

### 3.1 Rules that fixed picture faults and device losses

Each entry is a fault that reached the screen or lost the device, and the rule that keeps it away.
Optimisations have broken these before, so:

- Before changing a file named here, read its entries. A faster version must still keep the rule.
- Do not weaken or remove a guarding test to make a change pass. Where the guard is a recording,
  repeat the recording.
- A new fix adds its entry here in the same commit: symptom, cause, rule, guard.
- A rule that has to go is replaced in this list, with the reason and the run that shows it.

**Order of work**

- **I1. The record thread takes submissions in submission order across queues.**
  Symptom: shadows missing for single frames. Cause: Wave 11D (`8cc70dcf46`) let queue 0 run ahead
  while a render pass was open, to save pass breaks, so an async compute pass was recorded after
  later draws and its write retired shadow maps those draws had just made. The game orders these
  passes only by submission; there is no label wait to rely on.
  Rule: `runSharedThread` (`RecordLoop.cpp`) picks the lowest submission among queues that are not
  parked. Never prefer a queue to save a pass break.
  Guard: cabin recording (below).
- **I2. An earlier submission still being resolved holds back newer work, for a bounded time.**
  Cause: I1 alone sees only work that has reached a record queue; a lane can still be resolving an
  older submission. Rule: `RecordQueue::Expect` is called before a submission is pushed to a lane,
  and `EarlierWork` holds newer work for at most `APS5_RECODE_EARLIER_WORK_US` in total for each
  awaited submission. A parked queue is never waited for. The limit is what prevents a deadlock, so
  do not make the hold unbounded.
  Guard: `testExpectedSubmissionsEndInOrder`, `testEarlierWorkIsHeldForABoundedTime`
  (`UnifiedRecordQueue.cpp`).
- **I3. Compute dispatches do not overlap on the GPU by default (user, 2026-12-24).**
  Symptom: device loss in 007 and Astro Bot. History: `5ba83f696f` (`r1855`) turned overlap off and
  widened the barrier at the start of a run; `ee7168550a` (20 Dec) turned it back on together with a
  stricter check for shader pointers no known range covers; it is off again since the shadow fixes
  of 24 Dec, as a safety measure. The separate `APS5_RECODE_COMPUTE_EPOCH_OVERLAP` caused a GPU
  time-out (`r1824`) and stays off too.
  Rule: `overlapsDispatches()` is true only for `APS5_RECODE_NO_DISPATCH_OVERLAP=0`. Turning it on
  by default is the user's decision and needs repeated long runs of 007 and Astro Bot without a
  device loss. A shader with an access that cannot be attributed takes the full barrier even then.
  Guard: the attribution cases in `BdaContracts.cpp`; long runs.

**GPU image table (`GpuImages.cpp`)**

- **I4. An image the GPU writes gets its table entry before a shader can read it.**
  Symptom: shadows flickering (depth maps), and whole cabin frames going nearly black (the filtered
  shadow map a compute pass writes). Cause: the game allocates these at new addresses each frame; a
  key with no entry reads zero for that batch and was bound only after the miss.
  Rule: the first GPU write of each image generation is noted (`Images::NoteReadyImage`) and
  `Directory::BindReady` binds the key forms that shaders have used for that shape, before the next
  dispatch. Any faster prepare path must still see pending ready images (`Directory::ReadsAny`).
  Colour images keep every address bit; they are only 4 KiB aligned.
  Guard: `testReadyImages`, `testReadyColorImages` (`UnifiedGpuImages.cpp`).
- **I5. A replaced table entry is held until the batches that may read it complete.** Dropping the
  owner or its slot early is a use after free on the GPU. Rule: replaced entries go to `held` with
  the open serial and are released by `Release(CompletedThrough())`.
  Guard: the release checks in `testLifecycle` and `testSlotOwnerHeldUntilRelease`.

**Depth records and metadata**

- **I6. Starting a depth map does not retire that same map.** Symptom: shadows missing for single
  frames. Cause: a late metadata clear, applied while the draw prepares its depth target, counts as
  a write and retired the record being started.
  Rule: `RetireOverlapping` is given the record being started (`startingDepth` in
  `DrawRecorder.cpp`) and skips it. Guard: cabin recording; there is no unit test, it needs a device.
- **I7. Each drawn depth plane is saved once.** Symptom: black rectangles. Cause: a record handed
  over for its depth plane alone stayed marked as drawn, so the next writer wrote the old plane over
  a newly recorded HTILE clear. Rule: drawn state is kept per plane (`DrawnPlanes`).
  Guard: `testEachDrawnPlaneIsSavedOnce` (`UnifiedDepthHtile.cpp`). Fixed in `cb0c2b26c0`.
- **I8. A metadata clear not yet applied outlives the target it was matched to.** Symptom: black
  flicker over the ocean. Cause: the clear was matched to an abandoned target at that address and
  dropped with it, so the new target's CMASK stayed zero and tile passes skipped it.
  Rule: when a target is forgotten, detached or given a new layout, the ranges behind its pending
  clears return to the early write list. Guard: `UnifiedMetadataClears.cpp`. Fixed in `9f4754d259`.

**Storage tables, transient images and memory**

- **I9. Binding a storage table is not a write to every element.** Symptom: NaN and magenta history
  buffers; when the rule was applied to small tables too, a nearly black interior.
  Rule: only large bindless tables bind speculatively (`isBindlessStorageTable`) and only stores the
  shader reports count as writes; small tables mark their records written at once.
  Guard: none; cutscene run (`r1863`, `r1866`).
- **I10. The mirror does not evict or release live buffers by default.** Symptom: character T-pose,
  missing textures, checkerboards and a shader time-out at the beach. Cause: a shader reading an
  unbound mirror page has no fault recovery and reads zero.
  Rule: `APS5_RECODE_MIRROR_EVICT` stays opt-in and `APS5_RECODE_MIRROR_IDLE_FRAMES` stays 0 under
  mirror addressing. Guard: none; beach run (`r1866`).

- **I11. The end of a host write reopens what a consume closed while it was running (Windows).**
  Symptom: mottled green and blue textures on sleeves, legs and furniture that stay wrong for
  seconds. Cause: 007 loads textures with overlapped reads straight into guest memory. Windows locks
  the pages when the read starts, so its bytes land without a fault even after a consume has made the
  page read-only again. The bytes never reached the mirror, and on a GPU-shared page the saved copy
  then hid them from later uploads.
  Rule: every host write reports its end (`gpuHostWriteDoneHook` in `GuestArena.cpp`), and
  `MemoryCore::FinishHostWrite` reopens the range if a consume started since the write began. On a
  shared page only the bytes the write covers are sent, because the rest may belong to the GPU.
  Do not skip the end report on a fast path, and do not clean pages outside a `CleaningScope`.
  Guard: `testHostWriteLandingAfterAConsume`, `testPartialLandingInASharedPage`
  (`UnifiedHostWrites.cpp`).

- **I12. A descriptor table the GPU fills is read as of the reader's place in the stream.** Symptom:
  magenta and overexposed frames that then stay in the history buffers. Cause: 007 fills its shared
  descriptor table (`0x3f00000000`) every frame with two scatter dispatches, and the lanes and
  builders resolve shaders before those dispatches have run, so they used last frame's entries.
  Rule: `TableUpdates` recognises the scatter programs by their code, applies them on the lane and
  keeps four versions of each entry; a reader sees only updates before its own submission and packet.
  Every resolve path that reads guest memory asks it first (`ShaderMemory`, `ReadLists`, `GpuImages`,
  the capture memo), and any other write to the table drops the tracked copy. A new path that reads
  descriptors must do the same and must run inside a `PointScope`.
  A lane that needs an earlier submission's table writes waits until the last of them is applied
  (`DecodeOrder::EarlierWrite`), and does not wait for submissions without one. Do not shorten the
  500 ms limit to save time: a reader that gives up uses old descriptors. With 4 ms that happened
  about 300 times a run, with 40 ms 3 to 22 times. The longest wait measured was 111 ms (first shader
  builds on the graphics lane); with 500 ms none gave up and frame times did not change. The log line
  `[recode-table-updates]` must say `0 timed out`.
  The table's own writes are told apart from others by their place in the stream (`AppliedPoints`),
  never by program address: 007 keeps two copies of the scatter shader and alternates them every
  frame. Comparing with the last address seen could drop the whole table; its contents then stayed
  unknown, builders waited for the GPU and the lanes for the builders, and the game sat in the menu
  at a third of its speed. Every drop prints its cause.
  Guard: `UnifiedTableUpdates.cpp` (`testAwaitedWrite`, `testLastTableWrite`, `testAppliedPoints`); cutscene run with no
  magenta frame and few time-outs in `[recode-table-updates]`.
- **I13. A capture does not wait for the GPU to decide a branch.** Symptom: frame time spikes of 27
  to 41 ms once I12 was in place. Cause: some shaders branch on a light index the GPU writes, and the
  capture read it back. Rule: a condition over a word with a pending GPU write counts as undecided
  and both sides are captured (`ShaderMemory::skipsPendingBranch`), on the block paths as well as the
  word path; only a capture that then fails is repeated with waiting.
  Guard: `[recode-owned]` faults a frame stay near zero in the cutscene.
- **I14. A metadata clear does not touch results a shader wrote without compression.** Symptom: the
  whole picture dims for one frame, subtitles stay bright. Cause: transient memory is reused, so a
  write over the CMASK or DCC of an earlier target left a clear pending at the address of an image
  that compute had since written; the upscaler's read applied it and zeroed the image.
  Rule: a record written through a descriptor with compression off is `rawWritten` until it is drawn
  as a target or refilled from memory. A clear found on such a record by a raw read, a write-back or
  a hand-over is not applied: `Forget` returns its ranges to the early list for the next target (I8).
  Guard: `testAClearSkipsRawComputeResults`, `testASkippedClearReachesTheNextTarget`
  (`UnifiedMetadataClears.cpp`); cutscene run with no full-frame dip in brightness.

- **I15. Depth that was cleared and never drawn reads as the clear value.** Symptom: about three
  image-table misses a frame, each followed by a depth record built from leftover memory. Cause: the
  game clears a shadow map by filling its HTILE with zeros and reads it without drawing; the pixels
  under it belong to whatever used that transient memory before.
  Rule: a compressed depth T# with no live record whose whole HTILE the GPU has filled is not bound
  (`ClearedDepth`): the shader's miss already reads 0, this engine's clear depth. One clear to another
  depth turns the rule off. Creating or superseding a depth record forgets the fill, so depth that was
  drawn never reads as cleared.
  Guard: `testHtileFillsAreFoundByAddress`, `testOneNonZeroClearEndsReadsAsZero`
  (`UnifiedDepthHtile.cpp`), the cleared-depth case in `testLifecycle` (`UnifiedGpuImages.cpp`).

- **I16. A busy page counts as checked only for submissions made before the check.** A draw may skip a
  busy page if the page was checked after the draw's own submission entered `Submit`; it need not be the
  newest check. A finished wait on a label the game wrote, a pipeline park, a frame end and the 8 ms
  safety step raise the floor for every submission (`BumpConsumeEpoch`); a new submission raises it only
  for itself (`NoteSubmissionEpoch`). Any new place where the game can hand data to work already
  submitted must call `BumpConsumeEpoch`, or draws read old bytes. Only code that records an operation
  may pass `BusyCheckFloor()` to a consume; everything else uses the current epoch. Tests:
  `testBusyCheckServesEarlierFloors`, and the submission cases in `UnifiedProtector.cpp`.

- **I17. Content hashes mix their lanes with multiplications, never with shifts and XOR alone.** Symptom:
  a page or descriptor block that really changed is taken as unchanged and the GPU keeps old bytes until the
  next change. CRC32C is linear, so equal changes in several lanes cancel when the lanes are only shifted and
  XORed: the page hash missed about 1 in 35,000 whole-page fills, and an SSE4.2 variant of `digestBytes`
  (compiled only with a raised `-march`, so never in a normal build) missed 1 in 8 changes that moved two
  addresses alike. Lanes go through `PageHash::Fold`. A faster variant for newer CPUs is chosen at run time,
  not by compiler flags, and has to pass the same test. Test: the 4,000 fills in `testPageHashGuarded`
  (`UnifiedProtector.cpp`).

- **I18. A consume announces pages before it marks them clean, and its upload is queued before the
  announcement ends.** Between the two, a page looks clean while its new bytes are not queued yet, so a
  draw that skips it reads old bytes. An operation asks for its uploads only after its own consume, and
  waits for every announced page it touches (`ConsumePublishes::AwaitOver`); one whose addresses are not
  all known waits for every consume (`Await`). Every path that takes a page (hashed, watched, rearmed)
  has to announce it first. A lane may skip its consume only when one that **started** after the
  submission took its number has **finished** (`ConsumeTickets`): one that was already running may have
  passed the page before the game wrote it. Tests: `agc_unified_consume_publishes`,
  `testConsumeAnnouncesWhatItReturns` (`UnifiedProtector.cpp`).

- **I19. A page the table history covers is flushed before any word of it comes from guest memory.** The
  history (`TableUpdates`) serves a table page without waiting for the GPU's own copy, so the flush is
  skipped (`Page::unflushed`). Any other source needs it first, or the draw reads bytes from before the
  GPU's update: every new way to fill a `ShaderMemory` page calls `flushDeferred`, and a page whose words
  came from more than one history version keeps no `known` stamp, so it is compared word by word.
  `APS5_RECODE_DEFER_KNOWN_FLUSH=0` turns it off. Tests: `agc_unified_known_pages`.

- **I20. An image-table element that keeps the placeholder is woken by every event that could give it an
  image.** Tables pass from version to version without looking these elements up again
  (`TableImages::taken`), so a missed event leaves the image black for good. The events are: a record made
  at its address, a record there that gets its content (`SurfaceTable::Seed`), and a CPU write to its
  memory. A woken element gets the full lookup, and dropping the waiting list
  (`forgetWaitingElements`) makes every table look all of them up again. A new way for a record to start
  backing an address calls `noteCreatedLocked`. A map written ahead (`Tables::Uploads`) is taken once and
  only while its device is attached. `APS5_RECODE_TABLE_TAKEOVER=0` and `APS5_RECODE_TABLE_UPLOAD_AT_RECORD=1`
  turn these off. Tests: `testWaitersHearOfNewAndSeededRecords`, `testUploadsSurviveADetachWhileWriting`.

**Checking a change against these rules**

1. `ctest -R "^agc_unified|Srt"`.
2. A cabin recording: `scripts\cutscene-record.ps1` with `-From 62 -Seconds 112`, then
   `scripts\flickscore.py -s 5 -t 32` against the last good run. One run varies, so also look at the
   worst frames.
3. For ordering, lifetime, layout or barrier changes: a run under Vulkan synchronization validation,
   compared with the same run on the previous driver, and repeated full-length runs with no device
   loss.

## 4. Architecture: the finished core

### 4.1 Threads and stages

```
game threads --submit (copy only)--> lane, one per queue
   lane: decode -> structural key -> plan hit? --yes--> replay item (plan, patch, read-list results)
                                              --no---> builders (full resolve, capture) -> commit
   record, one thread, all queues, guest order:
         run prologue -> per operation: patch and emit -> run epilogue
   encoder (Vulkan calls) -> GPU -> completion -> landings -> release of labels and flips
```

| Stage | Thread | Does | Target at the 007 beach |
|---|---|---|---|
| Submit | game thread | Copies the submission and its register lists; the consume belongs to the lane (decision 15) | under 1 ms a frame |
| Lane | one per queue | Decode, structural key, run detection, read-list replay, replay item or hand-off to the builders | 2.5 us a replayed operation, 6 ms a frame |
| Builders | pool of 2 | Full resolve, capture and program build for misses and verification frames | misses at most 5 % of operations |
| Commit | one | In-order hand-off of finished builds to record | misses only |
| Record | one | Replays runs; records misses through the full path | 2 us an operation plus 10 us a run, 8 ms a frame |
| Encoder | one | Vulkan calls the record thread deferred | 3 ms a frame |
| Host copy | one | Landings of GPU results into guest memory | off the release path |
| Releases | one | Labels and flips after completion and landings | 1 ms after completion |

Yōtei has about 6,400 operations a frame. At these targets one lane and one record thread take 16
and 21 ms; section 6.2 decides there whether queues split across lanes or runs across record
threads, by measurement.

### 4.2 Replay on the lane

A frame of a console title is the same program every frame with new data. At the 007 beach 98 % of
operations repeat their structure, and what changes per frame is data: user-data words pointing
into per-frame rings, the bytes behind them, draw counts and the placement of transient targets.

- **Structural key.** The decoder hashes each operation's packet and the register writes it depends
  on, leaving out its data words (user-data registers holding addresses, draw address and count
  words); about 0.2 us an operation (estimate, `archive\notes\DESIGN-REPLAY.md`). Not built yet: F2 adds
  it to `DecodeState` (`Decoder.cpp`) and carries key and patch in `Operation` (`Operation.hpp`).
- **Runs.** Operations of one queue between sync points. The run key is the sequence of structural
  keys; a run that matches last frame's run at the same place is replayed as a whole.
- **Plan.** Learned from the first full resolve and record of a structural key: programs and
  pipeline, binding layout, per stage the read list, image roles (targets by pass slot, sampled and
  storage images by T# words), and the record decisions of 4.4. Kept while used in the last few
  frames; immutable once published.
- **Replay of one operation.** Look up the plan; run each stage's read list against the patch's
  pointer words (the bytes behind them are read from guest memory, as the capture does today);
  compare the key words with the plan's. All equal: the lane emits a replay item (plan, patch,
  buffer ranges, image keys) and the builders do nothing. A key word differs: the operation goes to
  the builders, and their result replaces the plan.
- **What a read list must cost.** About 0.5-1 us a stage. It replaces the capture's 60-65 us miss
  (85 % of misses are pointer words, which the read list treats as addresses, not keys) and its
  3.8 us hit. It is a flat list of reads and compares built when the plan is learned, not the SRT
  evaluator (`EvaluateRuntimeSourcesImpl`, in the recompiler's `SrtWalker`, left its SRT tape
  unused in 99.998 % of calls at r1432b).
- **Words the GPU wrote** (indirect arguments, descriptor tables a dispatch writes, such as the
  bindless heap at `0x3f00000000` at the beach): never read by the lane. The shader reads them
  (4.5), so no lane or builder waits for the GPU.
- **Verification.** Every Nth frame (`APS5_RECODE_REPLAY_VERIFY=N`) the builders run the full
  resolve beside the replay and compare the results. A mismatch poisons the plan for 30 frames and
  is reported through `Downgrades`. Sync operations always take the full path.
- **Measured in cycle 1 (beach, r1729).** The lane replayed 3.3 % of draws and dispatches. Of its
  misses, 79 % had no plan because 74 % of stages got no read list (SRT walks with control flow
  73 % of those stages, image tables 27 %), 16.5 % were indirect draws (refused as GPU-written) and
  about 4 % changed a key word. So read lists follow branches with their conditions as key words
  (C2a), draws read image tables on the GPU too (C2b), and indirect draws take plans (C2c).

### 4.3 Memory

Guest memory the GPU uses falls into three kinds. The mirror (one sparse device buffer over a
window from guest address 0), the ledger, image records and completions keep their revision 3
form.

**Stream memory.**
- What: 2 MiB regions the CPU writes in at least 6 of the last 8 frames, that the GPU never
  writes, and that shaders read only through ranges the CPU resolved: known buffers, vertex and
  index ranges, indirect arguments the CPU wrote. At the beach: the rings at `0x424a..` to
  `0x424c..`, `0x3515600000`, `0x3a6c800000`, `0x3a6cc00000`, `0x3000000000`, about 7 MiB a frame
  (r1718-dr-a tally).
- Not protected, not hashed, not consumed, not uploaded to the mirror; no write faults.
- When record reaches a run, it copies every stream range the run's operations reference into the
  upload ring in one batch, and each operation reads its copy. This is today's per-operation
  known-buffer copy without the page states, digests and consumes around it.
- Why this is safe: the game writes an operation's bytes before it submits it and rewrites them
  only after the fence of that work, which we release after the GPU finished it. Today's copies
  rely on the same rule, and the picture is right with them.
- A region that breaks a condition goes back to tracked memory at once, and the report names it:
  a GPU write, or a shader read through an address the CPU did not resolve (the mirror would serve
  it stale, the W3 failure).
- Cycle 1 at the beach: no region qualified. Shaders read every candidate through the mirror (V#
  words embedded in the command-buffer ring), through tables or images, or through computed
  addresses. The rings stay tracked memory (870 write faults a frame). Stream memory that also
  serves mirror reads, or write watching in place of write faults, is a cycle 3 candidate (6.1).

**Tracked memory.**
- Everything else the CPU writes and the GPU reads: textures, static buffers, rare updates.
- A write fault opens its 64 KiB unit. The lane consumes the dirty set when it starts a
  submission (decision 15), and the uploads are recorded in stream order before the submission's
  first run. W1 made LEGO worse with the full consume on the lane; F1 measures the lane against
  `Submit` again once the consume covers tracked memory only.
- Operations do not consume. A plan lists the tracked regions it reads; the run prologue compares
  their generations once per run.
- Two rules from the cycle 1 beach device loss (section 10). A busy page rearmed to clean and
  read-only is compared with its stored hash after the protect, never through the epoch's cached
  result, so a store between the consume's hash and the protect still reaches the mirror. A driver
  store or device write that settles dirty pages uploads their CPU bytes outside the written range.

**GPU-written memory.**
- Stays in the mirror; lands on the CPU when the CPU reads it (a fault on a GPU-owned page) or
  ahead of time.
- Today 31 such faults a frame, probably most of the 16 ms of fault handling the counters do not
  attribute (F8 measures it). Pages the CPU read after a fence in recent frames land before that
  fence is released (readback ahead keyed by the fence, not by the batch).

**Images.** Records per shape, parked and revived (decision 17); bytes travel between shapes only
when the new one is read before it is written. Replay adds one rule: plans name colour and depth
targets by pass slot, resolved once per pass, because the game places its transient targets anew
each frame.

### 4.4 Record

One thread for all queues, in guest order. Today each operation re-derives its bindings, consumes
memory, checks pages, copies and digests its known buffers, hands over images and notes its writes
one by one. In revision 4, for a replayed run:

- **Prologue, once per run:** one ring allocation and one copy batch for all stream ranges of the
  run; generation checks of the tracked regions, image records and tables the plans name; tracked
  uploads recorded once; pass targets resolved once per pass.
- **Per operation:** write the patch into the per-draw word block, point the known-buffer anchors at
  the ring copies, emit the plan's command sequence through the encoder (pipeline, sets, push
  offset, vertex and index, draw or dispatch). Learned decisions (barriers, pass placement,
  hand-over results, write-backs for readers) are replayed, not re-derived.
- **Epilogue, once per run:** write notes and record-written marks merged per range and owner.
- **Fallback:** a failed check sends that operation, not the run, through the full record path,
  and relearns its plan.

Design detail for plans, checks, runs and verification: `archive\notes\DESIGN-RECORD-TAPE.md` sections 1
to 3 (the tape's run prologue and known-buffer batching are replaced by the stream copy above;
its run consume was built and reverted in r1717 and is not needed).

### 4.5 Descriptors and addresses

- **Images and samplers:** one global heap. T# and S# words become slots through a memo keyed by
  the words. A table of T# a shader indexes is mirrored as a table of slots. A table the GPU writes
  is read by the shader through a GPU-side T# table (`archive\notes\DESIGN-B-PORT.md`), so no CPU read
  waits for it.
- **Buffers the CPU resolves:** the read list gives the address and size. Stream ranges are served
  from the run's ring copy; tracked and GPU-written ranges from the mirror.
- **Addresses the shader computes:** mirror base plus guest address, one add.
- **Words the GPU wrote:** the shader loads them from the mirror (indirect arguments, V# formed by
  compute, tables a dispatch stores); they never enter a key.
- **Per-draw data:** a ring buffer bound once per batch, one offset per operation.

### 4.6 Shaders, pipelines and GPU work

- Upstream's recompiler is the only compiler: one module per guest program and interface, disk
  cache, pipeline journal and libraries; builds run on the pool and never on a stage thread.
- **GPU budget 14 ms a frame at the beach (now about 19).** Work by GPU time per program
  (`APS5_PROFILE_GPU`): the largest dispatches (`46bc8ad89620` 3.6-4.2 ms, `845afc0d3193` 1.7 ms,
  `898de76ccde7` 1.6 ms), copies caused by image hand-overs and write-backs, detiles (about 3 ms a
  frame). Fused multiply-add on `46bc8ad89620` saves 0.5 ms but stays opt-in: a codegen change
  makes the beach load's pipelines cold, and the 007 loading crash (`RenderThread +0x17bd927`)
  follows our record thread parking on cold pipeline builds (section 10).
- **Builds must not park the record thread for seconds at a load.** Recode draws use a heap set,
  which upstream's pipeline-library fast link refuses, so every new draw pipeline is a full driver
  compile. Candidates (cycle 3): pipeline libraries for heap-set draws, an unoptimized first build
  swapped for the optimized one later, journal replay of the recode's pipelines at boot.

### 4.7 Completions and the latency chain

- Labels, end-of-pipe events and flips are released in stream order after the GPU work before them
  has completed and its landings are done (revision 3, C4b). Releasing them earlier is not done: it
  breaks the console's contract and the game's reads of GPU results.
- The game keeps two frames in flight and also waits on fences inside its frame. The period
  follows P = (7 + S + L) / 2 (r1633, r1635), where S is the game's submit span and L the time from
  its last submission to the release. Today S is 53 ms because it holds the mid-frame waits, and L
  is about 62 ms (lane 36.6, record 24.1, release 1.8).
- With replay, a submission's operations clear lane and record in well under a millisecond, so L
  is about the GPU's tail and S about the game's own work. With S near 10 ms and L near 14 ms the
  period is about 15.5 ms, set by the GPU.

### 4.8 Our work on the game's threads

From the render thread's profile (r1719), our HLE costs it 12 ms a frame. Once the chain stops
holding the game, this is on the frame's path:

| Item | ms a frame | Change |
|---|---|---|
| `GuestCopyOut`, our HLE writing into guest memory: waits on the memory core mutex (`MemoryCoreHold`, 26 %) and on the `WindowsMappings` lock in `BeginHostWrite` (30 %), a `VirtualQuery` on every call (18 %) | 4.3 | Host writes without either lock and without `VirtualQuery` (principle 9; the core's page table knows the page) |
| `sceAgcCreateInterpolantMapping` | 2.9 | Cache the result by its inputs |
| Write faults on the render thread | 1.5 | Stream memory |
| Other HLE (shader preparation settle, waits in Agc calls) | 3.5 | Profile again after the above |

The game's submit thread spends about 7 ms a frame in our `Submit`, 3.9 ms of it in the consume;
with stream memory and decision 15 the consume leaves it and covers tracked memory only.

### 4.9 Frame rates and render size

A title runs no faster than its own pacing, game speed and guest threads allow (none of the five
is checked above 60 fps). Many titles change their render size with the GPU time they measure, so
every timing carries the viewport sizes drawn (`[recode-extent]`, `extent=` in the BENCH line); two
runs whose extents differ are not a comparison.

### 4.10 Platform

Windows with a framed title is the designed case. Linux can deliver faults on an alternate stack
and should need no framing; not checked. Nothing Windows-only is called from shared Unified code.
A title that fails framing, or a device without sparse residency buffers and device addresses,
stays on an existing backend.

### 4.11 Ray tracing (kept; after the base games)

A title that traces rays walks a BVH in guest memory with an intersect instruction, which the
recompiler translates today (the correctness reference). The native path is a recompiler pass that
replaces the walk with a ray query plus acceleration structures built from the guest's BVH data,
under the one ledger. Evidence: GTA5 Fidelity on Kyty, 41 fps emulated against 66 native. Which of
the five titles trace rays is not checked (phase RT).

### 4.12 Hardware-adaptive GPU and CPU extensions (auto-enabled when supported)

Every optional GPU extension, OS primitive, and CPU ISA/cache feature is probed once at boot, logged in `[recode-caps]` (GPU/OS) or `[recode-cpu-cache]` (CPU), **auto-enabled by default when supported**, and falls back cleanly on older hardware without crashing or regressing. Each feature keeps an `APS5_RECODE_*=0` opt-out switch for A/B timing and fault isolation.

Ranked by expected frame-time impact:

| Priority | Feature | Probe & Auto-Enable Condition | Fallback on Older Hardware | Switch |
|---|---|---|---|---|
| **Tier 1 (Cycle 11)** | **ReBAR (`DEVICE_LOCAL \| HOST_VISIBLE`) for non-sparse rings** | Non-sparse `DEVICE_LOCAL \| HOST_VISIBLE` memory type + sufficient heap budget (per-draw word ring, stream upload ring, GPU image-table pub buffer) | `HOST_VISIBLE` staging + `vkCmdCopyBuffer` | `APS5_RECODE_REBAR_RINGS=0` |
| **Tier 1 (Cycle 11)** | **Dedicated Async Transfer Queue + `VK_KHR_timeline_semaphore`** | Distinct `VK_QUEUE_TRANSFER_BIT` family + timeline semaphore support; overlaps `ResidentUploads` and `host copy` landings (~45 ms) | Single graphics queue + binary semaphores/fences | `APS5_RECODE_ASYNC_TRANSFER=0` |
| **Tier 1 (Cycle 11)** | **Windows `MEM_WRITE_WATCH` (`GetWriteWatch`) for tracked ranges** | Private singly-mapped `MEM_WRITE_WATCH` pages; replaces 275/frame write faults (22 ms handler + TLB shootdown IPIs) | Lock-free page-fault tracking (Linux & shared/aliased mappings) | `APS5_RECODE_WRITE_WATCH=0` |
| **Tier 2 (Cycle 12)** | **`VK_EXT_descriptor_buffer`** | Extension + descriptor buffer properties; replaces `vkUpdateDescriptorSets` / pool churn with `memcpy` + `vkCmdSetDescriptorBufferOffsetsEXT` | `VK_EXT_descriptor_indexing` descriptor sets | `APS5_RECODE_DESCRIPTOR_BUFFER=0` |
| **Tier 2 (Cycle 12)** | **`VK_EXT_shader_object` + `VK_EXT_extended_dynamic_state3` cold-start path** | Both extensions supported; binds individual stages on cold shaders while LTO-linked GPL (`C5a`) builds in background (avoids 35–40 s load stalls) | GPL (`C5a`) / monolithic pipelines | `APS5_RECODE_SHADER_OBJECT=0` |
| **Tier 2 (Cycle 12)** | **Low-latency OS waits (`WaitOnAddress` / `futex`)** | `WaitOnAddress`/`WakeByAddressSingle` (Windows) or `futex` (Linux); sub-microsecond stage wakes with zero idle spin | `std::condition_variable` | `APS5_RECODE_FUTEX_WAITS=0` |
| **Tier 3 (Cycle 13)** | **Subgroup uniformity & integer dot-product extensions** | `VK_KHR_shader_subgroup_uniform_control_flow`, `OpGroupNonUniformBroadcastFirst`, `VK_KHR_shader_integer_dot_product` | Scalar / emulated SPIR-V | `APS5_RECODE_SUBGROUP_UNIFORM=0` |
| **Tier 3 (Cycle 13)** | **Runtime-dispatched `AVX2` / `AVX-512` SIMD** | `CpuCacheProfile` (`C10b`) ISA flags; 32–64 B/cycle dirty-page diffs, read-list key-word compares, bitset scans, streaming copies | `SSE2` / scalar | `APS5_RECODE_SIMD=0` |
| **Tier 3 (Cycle 13)** | **2 MiB Large / Huge Pages (`MEM_LARGE_PAGES` / `MADV_HUGEPAGE`)** | OS privilege / `MADV_HUGEPAGE` available; backs `PageTable`, `LanePlans`, and `RecordPlans` arenas to cut dTLB misses | Standard 4 KiB allocations | `APS5_RECODE_LARGE_PAGES=0` |
| **Tier 4 (Phase G)** | **GPU-driven multi-draw / indirect batching (`vkCmdDrawIndexedIndirectCount` / DGC)** | `drawIndirectCount` / `VK_EXT_device_generated_commands`; collapses repeated or GPU-written draw runs (Yōtei 6,400 ops/frame) | Per-draw `vkCmdDraw*` loop | `APS5_RECODE_MULTI_DRAW=0` |

## 5. Decisions

The user can reverse any of them. Numbers 1 to 18 are from revisions 1 to 3 (full text in
`archive\notes\RECODE-rev3.md`): 5 and the 4 KiB unit of 10 were replaced by 16, 6 by 14. Numbers 19 to 24
are revision 4.

1. **Fallback per title, not per draw.**
2. **A contiguous device mirror for computed addresses and GPU-written words**, not a GPU page
   table (mirror +6 % GPU against +28 % for a page table and +57 % for host memory).
3. **A mirror page with no memory bound reads as absent for that submission.**
4. **Base tree: current `upstream/main`**; the new core lives in a directory upstream does not
   have.
7. **A title that cannot reach its target** for its own pacing, speed or guest threads has its
   target restated by the user, with no per-title game patches.
8. **The mirror is mapped on the CPU where the device offers device-local, host-visible memory for
   a sparse buffer.** Machine A does not (C1a: `memoryTypeBits` 0x2), so CPU reads of the mirror
   there are GPU copies.
9. **Completions are released after the results before them have landed**; the guest's lead is
   capped at two frames by the game and the driver.
10. **No core-wide lock in a guest fault.** The common fault path is lock-free (a compare-exchange
    on the page state); host writes still take the memory core's mutex (4.8, F6).
11. **An image-only range holds no mirror memory, and sparse binds are batched.**
12. **The 16 GiB target is measured before it is restated** (Yōtei reached 18.3 GB before its first
    scene on the route).
13. **Every timing carries the render size.**
14. **Ray tracing is kept as an addition after the base games (user, 2026-11-21).**
15. **Uploads are captured on the lane, not in the guest's submit call (user, 2026-11-29).** Built
    as W1 (30 Nov) behind a switch and not adopted then (LEGO worse). On by default since 25 Dec:
    submissions take a number when pushed, and a lane skips its consume when one that started after
    that number was taken has finished, so a third of the consumes are left and write faults do not
    rise (`APS5_RECODE_CONSUME_ON_LANE=0` returns it to the submit call).
16. **64 KiB tracking units; guest threads may spend 2 ms a frame on write tracking (user,
    2026-11-29).** Its streaming chunks (W3) are replaced by stream memory (decision 20). Today
    20.9 ms a frame at the beach, mostly off the frame's path.
17. **One image record per shape, one current (user, 2026-11-29)**, parked and revived.
18. **GPU work is core work (user, 2026-11-29: the GPU stage starts now)**, reported per program
    on every title.
19. **(Revision 4) Replay repeated operations.** The lane resolves an operation fully only on a
    plan miss or a verification frame; the record thread replays runs. Measured basis: 98 % of
    operations repeat; per-stage tuning of the full path failed to move the frame (section 2.2).
20. **(Revision 4) Stream memory.** Per-frame CPU data is not write-tracked and does not go through
    the mirror; it reaches the GPU as copies of referenced ranges taken at record, once per run.
    Replaces busy pages, W3 and GPU fetch of CPU-written known buffers (P1).
21. **Work in full cycles: change, test, fix, retime, replan (user, 2026-12-09).** A cycle is
    built and tested whole before anything is timed. The frame moves only when lane, builders and
    record all drop (F3 to F5), so timing one part at a time would show little; each part keeps a
    switch so that the fix phase can isolate a fault.
22. **(Revision 4) Words the GPU wrote are read by the shader, including T# tables** (GPU-side T#
    table), so no lane or builder waits for the GPU.
23. **(Revision 4) No emulator thread spins while idle.** The encoder spins 2,000 yields before it
    sleeps and shows 85 % CPU for about 7 ms of work a frame; eight cores are shared with the
    game's threads.
24. **(Revision 4) Hardware-adaptive GPU and CPU extensions auto-enable when supported (user, 2026-12-11).**
    Every optional GPU extension, OS primitive, and CPU ISA/cache feature in 4.12 and `C10b`–`C10d`
    is probed once at boot, enabled automatically when supported, logged in `[recode-caps]` /
    `[recode-cpu-cache]`, and falls back cleanly on older hardware; each keeps an
    `APS5_RECODE_*=0` opt-out switch.

## 6. Build steps

### 6.0 Where the build stands (2026-12-10)

Built on `recode/main` (history in `archive\notes\RECODE-done-steps.md` and `archive\notes\RECODE-rev3.md`
section 6): front end with decode threads, snapshot rings and wait edges; memory core with
lock-free faults, second view, GPU-owned pages, diff landings, readback ahead and completions after
landings; the mirror over one window; heap-mode draws and dispatches with templates and memos;
the Shadow glue split into `Intake`, `RouteMemory` and `Reports` (S1); the record loop owning
every packet and flip; image records of every shape used by the five
titles, records per shape; builder pool with pooled dispatches, commit thread, encoder; route is
the full route by default, 007 has no fallbacks. Diagnostics: downgrade report, strict mode,
`[recode-fatal]`, stage counters, per-thread samplers including one for a game thread by name
(`APS5_SAMPLE_NAMED`), named core threads (`rc lane`, `rc builder`, `rc record`, ...).

Cycle 1 (F0 to F9; change phase `0604594d68`, test fixes up to `45a4ace749`, libs `r1729`): stream
memory with its census, structural key and runs, read lists, lane replay with moved targets,
record replay with record plans, tape and emit, fast host writes and the interpolant cache, vector
loads, blocking waits, the GPU image table and readback ahead. Each part has its own switch (rows
in `docs\dev\ENVIRONMENT.md`, commits in the Cycle 1 log of `CLAUDE.md`), and all are off by default.

Best frames (`notes\progress.json`): 007 beach 56.2 ms (r1719), Age of Mythology 16.7 ms (menu,
r1363), LEGO 47.1 ms (r1181), Ghost of Yōtei 148.6 ms (r1145), FF Resonance crashes at scene entry.

### 6.1 Cycle 2: make the replay core hit

**Cycle 1 outcome** (parts F0 to F9, built 9-10 Dec, tested and retimed 10 Dec at libs `r1729`;
the part texts are in `archive\notes\RECODE-rev4-cycle1.md` 6.1, the commits in the Cycle 1 log of
`CLAUDE.md`). All on runs the 007 beach at 63.7 ms a frame against 56.2 ms all off (section 10).
Every part runs clean after the busy-rearm fix (`45a4ace749`), but the replay core does not
engage:
- Lane replay covers 3.3 % of draws and dispatches, the record tape 0.3 % of draws and 1.3 % of
  dispatches as full hits. 79 % of the lane's misses have no plan because 74 % of stages
  get no read list (SRT walks with control flow 73 % of them, image tables 27 %); indirect draws
  are refused outright (16.5 % of lane misses, "GPU-written").
- So cycle 1's switches cost without paying: record 26.3 us an operation against 21.0 us all off,
  resolve 62-66 ms against 55-60 ms a frame. In the sampled all-on run the GPU image table's
  prepare and bind take 6.2 % of the record thread and the stream-memory checks about 3.3 %, with
  no stream region in use.
- Where the time goes with everything on (`rt1-on-sample`, section 10): the record thread is the
  bottleneck (about 83 % busy; draws 51 %, dispatches 22 %; binding draws' image tables on the CPU
  alone 13 %); the lane spends a third of its time on image tables (`PatchImageTables` 16 %,
  `TableResolutions::Find` 17 %); the builders wait 72 % of the time; the game's render thread
  spins on our fences.
- Stream memory finds no eligible region at the beach: every candidate is refused because shaders
  read it through the mirror (V# words embedded in the command-buffer ring), through tables or
  images, or through computed addresses (4.3). Write faults stay at 870 a frame.
- Working as designed: readback ahead (faults on GPU-owned pages 31 to 5.4 a frame), blocking
  waits (encoder 85-88 % to 54-55 % of a core), fast host writes (97 % of host writes on the own
  stack path), vector loads, the GPU image table for compute stages.

Cycle 2 makes the replay core hit, built as one change like cycle 1. Every part keeps its switch;
at test and retime all cycle 1 and cycle 2 switches are on.

**C2a. Guarded read lists** (4.2). Read lists for SRT walks with control flow, on with
`APS5_RECODE_READ_LISTS`; `APS5_RECODE_GUARDED_READ_LISTS=0` restores the refusal.
- Each block's condition becomes a guard output; the leaves a guard depends on are key words, so
  a hit takes the same branches. Learning walks the blocks as the SRT tape does (a condition that
  is not cleanly evaluable keeps both successors); only the active blocks' sources, images and
  flat slots are read and patched, inactive outputs keep their learned zero.
- Census: guarded lists, guard changes. Tests in `agc_unified_read_list`.
- Expect: read-list ineligible stages 2,425 towards 650 a frame (image tables only); lane plan
  hits up for the stages without image tables.

**C2b. Image tables in draw stages, keys bound in stream order** (4.5). Draw stages read their T#
tables through the GPU image table as compute stages do (`APS5_RECODE_GPU_IMAGE_TABLE_STAGES`
defaults to `all`; `compute` restores cycle 1). The table learns keys only from shader misses and
priming today. That costs 26 misses a frame for compute alone (each samples zero for one batch):
- 36 % follow a record change: the once-a-frame recheck finds no live record and retires the key,
  so 0 entries are refreshed in place.
- 64 % are new or evicted keys: transient targets are placed anew each frame, and 28,634 entries
  were evicted as unused in 155 frames with 11k of 32k slots live.

Draws would make this worse, because their CPU table refills are what primes the table today. So
the CPU binds the keys it can see at the operation's place in the stream:
- The lane reads each served table the CPU wrote and forms its keys (masked T# words, interface,
  sampler) without resolving them. Replayed operations do the same from the patched table
  address. Tables the GPU wrote, and tables too large to read per operation, stay on the miss path.
- The record thread checks each key at its operation:
  - current: nothing to do;
  - record changed: rebind here, with record creation and hand-over allowed as the CPU table path
    allows them, in place when the slot stays;
  - absent: bind and insert.
- Inserts reach the GPU before the batch runs, without breaking a render pass. A slot that changes
  inside a pass is published in order, and the pass break is counted.
- Entries are evicted for age only under pressure (above 75 % full).
- Expect:
  - stages refused for image tables: towards 0;
  - misses on tables the CPU wrote: from 26 a frame towards 0;
  - the lane's table work (about a third of the lane) and the record thread's `bindTableImages`
    (13 % of it): gone for served stages;
  - pass breaks: none in steady state (421 in 155 frames today);
  - the picture: unchanged.

**C2c. Indirect draws in plans** (4.2, 4.5). Indirect draws and dispatches take lane plans: the
argument address is a patch word, the arguments stay on the GPU (the draw or dispatch reads them
from the mirror), and base vertex and instance reach the shader without a CPU read. Find first
what the full path reads from the arguments on the CPU today (`LanePlans::Gate` refuses every
indirect draw).
- Expect: "GPU-written" lane misses (16.5 %) towards 0.

**C2d. Record plans by run content** (4.4). Record plans are keyed by run ordinal; runs equal the
run at the same ordinal of the frame before only 55 % of the time, any run of it 98.5 %. Key the
record plan by the run's structural keys, so a run that moved still replays.
- Expect: with C2a to C2c, tape full hits towards the lane hit rate; record towards 2 us an
  operation plus 10 us a run.

**C2e. Cycle 1 costs that do not pay at the beach** (4.3, 4.5). From the sampled all-on run:
- Stream memory with no region in use still checks every operation (`StreamMemory::PointedRegions`,
  `guardStream`, `PageTable::StreamOrCandidateIn`: about 3.3 % of the record thread). Skip the
  checks while no region is promoted or a candidate.
- The GPU image table's per-operation work (`DeviceTable::Prepare` 4.6 % and `Directory::Bind`
  1.6 % of the record thread, `Primer::Note` 1.4 % of the lane): find what each prepare repeats
  for an unchanged table and do it once per batch or per change.
- Expect: all on no slower than all off where plans miss (record 26.3 towards 21 us an operation
  before C2a to C2d pay).

**Cycle 2 closed (2026-12-10, libs `r1743`, commit `c5a551ea2b`).** Lane replay hit rate rose from
3.3 % to 72.1 %, record replay from 0 % to 63.7 % of operations, private commit dropped 17.1 ->
13.2 GB (-3.9 GB) and VRAM 7.9 -> 6.5 GB (-1.4 GB), and GPU-owned faults dropped 32.0 -> 3.6 per
frame. Frame p50 stayed 63.9 ms against 60.7 ms all off because GPU busy rose 64.3 % -> 83.8 %
(+14.5 ms GPU/frame, dragging `host copy` 35.6 -> 59.8 ms and `RenderThread` to 46.1 % fence spin)
from ~97 `ALL_COMMANDS` GPU image table publication barriers/frame and 2,019 render-pass breaks per
10 s, while 55.8 % of tape draws and 16.7 % (`Prepatched` indirect draws) stayed on the partial path
(`record` 42.8 ms).

### Cycle 3 (selected by measured frame-time impact)

**C3a. Eliminate GPU image table publication barriers and pass breaks** (4.5).
- `#1` frame-time bottleneck: GPU busy 64.3 % -> 83.8 % (+14.5 ms GPU/frame); 14,947 publications
  (~97/frame, each bracketed by `ALL_COMMANDS_BIT` barriers) and 2,019 render-pass breaks per 10 s
  (912 `batch`, 688 `miss`, 414 `check`).
- Narrow publication barriers (`TRANSFER_BIT` -> shader stage/read only, no `ALL_COMMANDS_BIT`
  stalls), coalesce/batch publications outside render passes, double-buffer/version miss-ring
  switches so `batch` breaks drop toward 0, and A/B test `APS5_RECODE_GPU_IMAGE_TABLE_STAGES=compute`
  vs `all` GPU cost.
- Expect: GPU busy back toward 64-68 %, `host copy` 59.8 -> ~35 ms, `RenderThread` fence spin down.

**C3b. Promote partial tape draws (55.8 %) and prepatched indirect draws (16.7 %) to full record-tape emission** (4.4).
- `#1` CPU bottleneck: `record` 42.8 ms (target < 15 ms). Put `Prepatched` indirect draws on the
  tape and lift the blockers keeping 55.8 % of draws and 35.7 % of dispatches on the partial path.
- Expect: full tape emission from 52.6 ops/frame toward >1,000 ops/frame; `record` 42.8 -> <20 ms.

**C3c. Cut beach write faults (904/frame, 33.1 ms handler) via `MEM_WRITE_WATCH` (`GetWriteWatch`) and skip unpaid stream-memory gates** (4.3).
- Skip `StreamMemory` per-op checks cleanly when 0 eligible regions exist, and move dirty-page
  tracking off page-protection faults onto `MEM_WRITE_WATCH` (`WindowsMappings`).
- Expect: write faults from ~900/frame toward <150/frame and game-thread fault handler 33.1 -> <5 ms.

**Cycle 3 outcome** (parts C3a to C3c, built and retimed 10 Dec at libs `r1744`, commit `76a7d1e425`).
All three parts hit their mechanical targets with 0 device losses and 0 record-replay/emit mismatches, and memory stayed 4.1 GB private / 1.4 GB VRAM below all off:
- **C3a** (`bb9eb9d834`): GPU image pass breaks dropped 2,019 -> 24-26 (`batch 0`, `check 0`).
- **C3b** (`ec59c08a0a`): full tape draws jumped 1.0 % -> 52.4-54.5 % (102k full), full dispatches 6.5 % -> 36.7-37.0 %, prepatched indirect 24,742 full / 6,114 partial / 0 ineligible; emitted 909-944 ops/frame.
- **C3c** (`76a7d1e425`): idle stream window collapsed 42.6 GiB / 1,930 gate checks -> 0.0 MiB / 0.0 in `rt3-on-a` (1 active 2.0 MiB region in `rt3-on-b`).
- **Where the time still sits**: GPU busy stayed at 82.6-83.1 % (+18.5 % above all off `64.4 %`, dragging `host copy` to 60.2-61.8 ms vs 35.1 ms off) despite pass breaks dropping 2,019 -> 25, pointing directly at C2b (`APS5_RECODE_GPU_IMAGE_TABLE_STAGES=all` graphics shader hash lookups + 144 publications/frame). On CPU, `record` stayed 42.4-50.2 ms despite 54.5 % full tape draws because `recordWithSlots` still derives 186k known buffers, 231k inputs, and 48k images plus `ChangeLog` work before `EmitList` (`record emit` 15.5-18.0 us/op).

**Cycle 4 outcome** (parts C4a to C4c, built and retimed 10 Dec at libs `r1745`, commit `7e9fece5a5`).
- **C4a** (frame-paced GPU image miss ring, `APS5_RECODE_GPU_IMAGE_FRAME_RING`): cut ring drains / stream ring switches from 6,388 / 6,282 to **147 / 147** (1 per frame).
- **C4b** (SSE4.2 CRC32C `digestKnownBytes` + lazy `allowed` in `guardStream`, `APS5_RECODE_FAST_DIGEST`) & **C4c** (non-RMW seqlock stores + 16-entry `recent` scan in `ChangeLog`, `APS5_RECODE_FAST_CHANGELOG`): cut `record` on `rt4-on-sample` to **39.35 ms** (`20.6 us/op`, `record emit` **11.60 ms** / `14.1 us/op`) and `rt4-on-b` to **42.15 ms** (`22.0 us/op`, `record emit` **13.07 ms**); `digestKnownBytes`, `ChangeLog::noteBucket`, and `guardStream` all dropped out of the `rc record` top-12 self profile.
- **Where the time still sits**: `rt4-off-b` ran **56.4 ms** (GPU busy **62.5 %**, `host copy` **36.67 ms**) vs `rt4-on-b` **66.3 ms** (GPU busy **84.4 %**, `host copy` **64.32 ms**), confirming that graphics-stage GPU image table hash lookups (`APS5_RECODE_GPU_IMAGE_TABLE_STAGES=all`) cost +22 % GPU busy and +27.6 ms `host copy` wait. Separately, cold draw pipeline builds (`rc draw builds`, 35-40 s monolithic compiles because `Pipeline.cpp::libraryKeys` refuses `resources.heap != VK_NULL_HANDLE`) stall `rc record` past 007's 2 s virtual-texture feedback timeout (`FirstLight007.exe+0x17bd927`).

### Cycle 5 (selected by measured frame-time & stability impact)

**C5a. Enable `VK_EXT_graphics_pipeline_library` for heap-set recode draws** (`APS5_RECODE_HEAP_PIPELINE_LIBRARY=0` off).
- Lift the `resources.heap != VK_NULL_HANDLE` refusal in `Pipeline.cpp::libraryKeys` and key the non-split 5-set `fullLayout` cleanly so recode draws link from cached shader library parts instead of compiling monolithic pipelines on cold shader encounters.
- Expect: cold draw pipeline builds drop from ~35-40 s stalls to fast library links, preventing 007's 2 s `RenderThread +0x17bd927` timeout crash when encountering new shaders.

**C5b. Default `APS5_RECODE_GPU_IMAGE_TABLE_STAGES` to `compute`** (`all` opts in graphics stages).
- Reclaim the +22 % GPU busy (+27.6 ms `host copy` wait) caused by GPU image-table hash probes in graphics pixel/vertex shaders while keeping compute stages on the GPU image table.
- Expect: GPU busy drops from ~84 % back toward ~63 %, `host copy` drops from ~64 ms toward ~36 ms, and all-on frame time beats all-off (`56.4 ms`).

**Cycle 5 outcome** (C5a opt-in heap pipeline library `b34ea2856c`/`1ad7f03ccb` + C5b compute-only GPU image table default `9133b84c47`, retimed 10 Dec at `r1748`).
- **C5b** cut GPU busy from **84.4 % -> 69.2 %**, `host copy` from **64.3 -> 47.7 ms**, and frame p50 from **66.3 -> 60.1 ms** (against `57.9 ms` all off).
- **Trade-off**: without graphics stages on the GPU image table, 831 stages/frame fell out of read lists (`image tables`), dropping lane replay 72.1 % -> 45.8 % and tape full draws 54.5 % -> 27.1 %, while `TableImages` lifted private commit to 16.4 GB and VRAM to 8.6 GB.
- Note: C5c (skipping non-storage-writing draws during cold pipeline builds) caused `read invalid at 0x0` device loss in `rt5-off-a` (`r1747`) and was reverted in `1ad7f03ccb`.

### Cycle 6 (selected by measured frame-time impact)

**C6a. Gate `consumeOnLane` on active `StreamMemory` regions** (`APS5_RECODE_STREAM_CONSUME_ON_DEMAND=0` off).
- `StreamMemory::Enabled()` currently forces `consumeOnLane` unconditionally even when 0 stream regions exist, raising write faults (`ENVIRONMENT.md`). Only consume on the lane when `AnyStream()` is true (or `APS5_RECODE_CONSUME_ON_LANE` is set).

**C6b. Fast high-word prefilter in `StreamMemory::PointedRegions`**.
- Reject non-pointer word pairs in a single 32-bit masked high-word range check before forming 64-bit addresses (`PointedRegions` was 1.0 % self of `rc record` in `rt5-on-sample`).

**C6c. 64 KiB/window copied-byte floor for `StreamIdleFrames`**.
- Require `StreamIdleMinBytes` (64 KiB) of stream copies before resetting the 64-frame idle timer, so tiny 0.1 KiB/frame copies don't hold a 2 MiB stream window and 1,900/frame gate checks open indefinitely.

**Cycle 6 outcome** (`e879a73362`, retimed 10 Dec at `r1749`, 0 crashes / 0 device losses across all 5 runs on attempt 1/3).
- `retime-cycle.ps1` now auto-selects the latest `rNNNN` and `"rt-$Libs"` prefix.
- All on (`rt-r1749-on-b`): frame p50 improved **60.1 -> 59.1 ms** (p90 **69.0 -> 67.9 ms**), GPU busy **69.2 % -> 61.2 %** (below all-off `65.2 %`), `resolve` **63.6 -> 60.2 ms**, write faults **823.5 -> 771.9/frame** (handler **26.7 -> 24.6 ms**), `record replay` **11.57 -> 9.33 ms**, `record emit` **8.02 -> 6.31 ms**, private commit **16,276 MiB**, VRAM **8,417 MiB**. Stream memory remained active on 2 regions (`0x3501800000` 32.0 KiB/frame, `0x3501a00000` 196.2 KiB/frame; 388 copies / 228.2 KiB in 0.0 us).

### Cycle 7 (selected by measured fault and record-path impact)

**C7a. Default `APS5_RECODE_GROW_FAULTS` on** (`APS5_RECODE_GROW_FAULTS=0` off, `MemoryCore.cpp`).
- `growsFaults()` opens the rest of a 64 KiB chunk (or up to 1 MiB sampled-image source) on a fault next to an already-opened hashed page, cutting write faults and the 24.6 ms/frame fault handler on game threads.

**C7b. Skip empty `tableReaper().Enqueue` in `bindTableImages`** (`DrawRecorder.cpp`).
- Avoid enqueueing an empty `RetiredBatch` on every `bindTableImages` call when `records`, `owners`, `bounds`, and `tables` are all empty.

**Cycle 7 outcome** (`49e0ed0ff7`, retimed 10 Dec at `r1750`, 5/5 runs passed on attempt 1/3, 0 crashes, 0 device losses).
- First time all-on beat all-off: **p50 58.1 ms** vs **61.2 ms** all-off (p90 **66.9 ms** vs **66.2 ms**), `171/171/170` presents/10 s.
- vs Cycle 6 (`rt-r1749-on-b`): write faults dropped **771.9 -> 348.7/frame (-54.8%)**, `resolve` **60.25 -> 54.66 ms (-5.59 ms)**, `record` **44.55 -> 43.58 ms**, `host copy` **48.30 -> 45.99 ms**, `p50` **59.1 -> 58.1 ms** (p90 **67.9 -> 66.9 ms**), private commit `16,614 MiB`, VRAM `8,504 MiB`.

### Cycle 8 (selected by sampled record-thread hotspots in `rt-r1750-on-sample`)

**C8a. Prefix-max binary search in `SurfaceTable::StaleOverlappingIn`** (`Images.hpp`/`Images.cpp`).
- Track running `prefixMaxEnd` in `staleFlat` and `upper_bound` on `prefixMaxEnd > address` (`StaleOverlappingIn` was `1.1%` self of `rc record`).

**C8b. Lazily-built flat prefix-max vector `flatByAddress` in `SurfaceTable::visitOverlapping`** (`Images.hpp`/`Images.cpp`).
- Replace the `std::multimap::lower_bound(address - widest)` walk in `visitOverlapping` with a cached `flatByAddress` vector + `prefixMaxEnd` binary search (`Overlapping` was `1.0%` self of `rc record`).

**C8c. Lazily-built flat prefix-max vector `flatSpans` in `MetadataClears::noteWriteLocked`** (`MetadataClears.hpp`/`MetadataClears.cpp`).
- Replace the `std::map::lower_bound({from, 0u})` walk in `noteWriteLocked` with a cached `flatSpans` vector + `prefixMaxEnd` binary search (`noteWriteLocked` was `0.9%` self of `rc record`).

**Cycle 8 outcome** (`4b8cc8928a` + fix `d4943f3676`, retimed 10 Dec at `r1752`).
- `C8b` (`flatByAddress`) regressed `Overlapping` to `12.7%` + `shared_ptr` churn (`p50 86.3 ms`) and was reverted in `d4943f3676` in favor of an `occupancy.Occupied` prefilter while keeping `C8a` (`StaleOverlappingIn` `1.1% -> 0.5%`) and `C8c` (`MetadataClears::noteWriteLocked` `0.9% -> 0.5%`).
- `rt-r1752` (`on-a` `p50 58.3 ms`, `on-b` `63.7 ms`, `on-sample` `62.0 ms`, 0 crashes / 0 device losses) recovered cleanly. All 7 proven perf switches were also defaulted ON in `b9b2c78ba1`.

### Cycle 9 (selected by sampled record-thread hotspots and per-frame heap churn)

**C9a. O(1) tail/containment fast path in `GuestRangeSet::Insert`** (`PassHazards.cpp`; `1.1%` self of `rc record`).
- Fast-path empty/tail-append/tail-merge before `std::lower_bound`, and skip `ranges.erase` on single-element updates.

**C9b. Zero-allocation flat open-addressed `PrefixSet` and skip unused ordinal vectors in `RecordPlans::Runs::Note`** (`RecordPlans.hpp`/`RecordPlans.cpp`; `1.0%` self of `rc record`).
- Replace `std::unordered_set<std::uint64_t>` prefix sets with a flat open-addressed `PrefixSet` swapped per frame, and skip `state.current` / `ordinalBroken` tracking when `byContent` is true.

**Cycle 9 outcome** (`61f14db99b`, retimed 10 Dec at `r1753` with empty `$Env` verifying all 7 default-on perf switches from `b9b2c78ba1`).
- `rt-r1753-on-sample`: **p50 57.9 ms**, p90 **67.2 ms** (`170/166/170`), GPU busy **62.2 %**, `resolve` **49.07 ms**, `record` **43.85 ms**, write faults **274.5/frame**.
- In the record-loop self profile (`loop-145-185.txt`), `RecordPlans::Runs::Note` dropped out of top-30 (`1.0% -> <0.5%`), `GuestRangeSet::Insert` dropped `1.1% -> 0.7%`, and `Runner::Step` dropped `91.1% -> 82.0%`.

### Cycle 10 (graphics CPU image tables in `ReadLists` & `LanePlans` + adaptive L1/L2/L3 CPU cache opts)

**C10a. Allow CPU image-table stages in `ReadLists` and `LanePlans`** (`APS5_RECODE_TABLE_REPLAY=0` off, on by default).
- Key non-patch `userData` words for CPU-table stages (`!gpuTables`, non-nested), track table + SRT read spans in `ReadList::tableSpans` against `Events::Shared()` and `PageTable::QuietIn`, and store `resolved.tableMap` + `tableUses` + `tableMap->owners` in `LanePlans::PlanStage` so graphics draws replay on lane & record tape without GPU image-table pixel-shader overhead.

**C10b. Runtime CPU cache & ISA capability probe** (`Unified\include\CpuCacheProfile.hpp` / `.cpp`, `APS5_RECODE_CPU_CACHE_OPT=0` disables all adaptive cache opts).
- Probes once at startup (Windows: `GetLogicalProcessorInformationEx(RelationCache)` + CPUID; Linux: `/sys/devices/system/cpu/cpu0/cache/` + CPUID) for L1D, per-core L2, per-domain L3 sizes, cache-line size, physical core count, SMT siblings, distinct L3 domains (CCD count), hybrid P/E layout via `CpuTopology::CpuSet`, and ISA flags (`AVX2`, `SSE2`, `PREFETCHT0`).
- Logs one `[recode-cpu-cache]` line at boot and derives safe per-machine gates so older or non-X3D CPUs never regress:
  - `canPinStages`: enabled only when physical cores >= 6 (matching `CpuTopology::ChooseReservedCore`), selecting distinct unparked highest-efficiency physical cores inside the largest L3 domain (no-op on 4-core / low-core CPUs).
  - `ntCopyThresholdBytes`: scaled to L2/L3 size (`max(256 KiB, L2 / 2)` on <= 32 MiB L3; `max(512 KiB, L2)` on > 32 MiB / X3D L3), with ISA dispatch (`_mm256_stream_si256` if AVX2, `_mm_stream_si128` if SSE2-only, `memcpy` fallback otherwise).
  - `prefetchDistance`: 1-2 ops ahead when `PREFETCHT0` is available, 0 otherwise.
  - `planCacheBudgetBytes`: proportional to L3 (`clamp(L3 / 4, 4 MiB, 24 MiB)`) so smaller-L3 CPUs do not thrash L3 with cold plans.
- Unit tests in `tests\UnifiedCpuCacheProfile.cpp` covering mocked 4-core small-L3 (no AVX2), 8-core single-CCD X3D, 16-core dual-CCD asymmetric L3, and Intel hybrid P/E topologies.

**C10c. Hot-path L1/L2 locality: POD replay arenas, cache-line alignment & prefetch** (`APS5_RECODE_CACHE_LOCALITY=0` off).
- Universal win across all CPUs (especially older/smaller-cache models): pack `ReadList` opcodes and `RecordPlans` `EmitList` streams into contiguous POD/index-based arenas (no `shared_ptr` refcount churn on the hot path, avoiding the `C8b` regression), cap hot plan retention to `planCacheBudgetBytes`, ensure `alignas(64)` separation on cross-thread hot atomics (`ChangeLog` seqlocks, `StageCosts`; `SpscRing` already has `alignas(64)`), and prefetch 1-2 ops ahead in `RecordLoop` / `Lane` replay when `prefetchDistance > 0`.

**C10d. Adaptive stage core pinning & non-temporal staging uploads** (`APS5_RECODE_STAGE_PIN=0` off, `APS5_RECODE_NT_UPLOAD=0` off).
- When `canPinStages` is true, pin `rc record`, `rc lane`, and `rc encoder` onto distinct physical cores in the largest L3 domain (avoiding SMT sibling contention with each other and with the game's `RenderThread`; no-op on < 6 physical cores). Keep Linux path/stub documented in `docs\recode\LINUX-PORTING.md`.
- In `ResidentUploads` / upload ring copies >= `ntCopyThresholdBytes` into write-combined staging memory, use runtime-dispatched non-temporal stores (`_mm256_stream_si256` / `_mm_stream_si128` + `_mm_sfence()`) so large uploads do not evict L1/L2/L3 plans; fall back to `memcpy` below threshold or without ISA support.

**Cycle 10 outcome** (`65572ef197`, retimed 11 Dec at `r1754`, 3/3 runs passed on attempt 1/3, 0 crashes, 0 device losses).
- `C10a` (`APS5_RECODE_TABLE_REPLAY`) was tested in `c10-verify` (`APS5_RECODE_REPLAY_VERIFY=30`) and discarded (doubled `replay` `5.1 -> 10.55 ms` and `read list` `1.06 -> 2.56 ms` without cutting `record` because 007 graphics T# tables change/defer frequently).
- Shipped `C10b` (`CpuCacheProfile` + `UnifiedCpuCacheProfile` 36/36 `ctest`), `C10c` (64 B atomic alignment in `StageCosts` & `Events`, L3-proportional `LanePlans` budget, `PREFETCHT0` in `RecordPlans::Emit`), `C10d` (adaptive physical-core pinning for `rc record`/`rc lane 0`/`rc encoder` + AVX2/SSE2 non-temporal staging uploads in `ResidencyService`), plus 4 `rc record` hotspot fixes (`Residency::TouchAll` versioned cache, direct `Target*` in `MetadataClears::FlatSpan`, hoisted `SampledHoist` in `prepareGpuImages` -> `bindGpuImage`, zero-alloc `DepthRecords::Overlaps` & early-outs).
- `[recode-cpu-cache]` probe: `opt=1 l1d=48KiB l2=1024KiB l3=96MiB(1 domains) line=64B phys=8 log=16 smt=1 hybrid=0 nt=avx2@1024KiB pin=1 masks=0x4000/0x1000/0x400 prefetch=2 planBudget=24MiB`.
- `rt-r1754-on-sample`: **p50 57.1 ms**, p90 **68.3 ms** (`175/175/175` presents/10 s vs `170/166/170` in `r1753`), GPU busy **63.7 %**, `record` **39.36 ms** (**-4.49 ms / -10.2 %** vs `43.85 ms`), `rc record` busy **77–80 %** (down from `85–86 %`), `libstdc++` tree walk `4.1 % -> 2.2 %`. `on-a`: p50 **57.6 ms** (`record 39.70 ms`), `on-b`: p50 **58.8 ms** (`record 39.83 ms`).

### Cycle 11 (write-shape replacement, `dynamic_cast` removal, and allocation-free `OverlappingInto`)

**C11a. Per-record write-shape replacement & zero-alloc `handOverShape`** (`DrawRecorder.cpp`).
- In `ownedRecord`, retire individual `gpuNewer` records covered by a new written shape (`record->key` inside `key`) without a GPU write-back when unchanged by other writers, and pass a string literal in `handOverShape` when `WatchesRecords()` is off.

**C11b. Eliminate `dynamic_cast<const Images::VulkanSurface*>`** (`Images.hpp`, `VulkanImages.hpp`, `DrawRecorder.cpp`).
- Add virtual `NativeImageHandle()` to `Images::SurfaceDevice` (overridden by `VulkanSurface`) and replace hot `dynamic_cast`s in `bindDeferredImages` and `ownedStorage` (`479.2 ms` `storage` split).

**C11c. Allocation-free `SurfaceTable::OverlappingInto`** (`Images.hpp`, `Images.cpp`, `DrawRecorder.cpp`).
- Add `OverlappingInto` reusing a scope-cleared `thread_local` vector in `ownedRecord` and `heldRecord`.

**Cycle 11 outcome** (`29d577b252` + fix `deb25504dc`, retimed 11 Dec at `r1756`, 3/3 runs passed on attempt 1/3, 0 crashes, 0 device losses).
- Per-record write-shape replacement in `ownedRecord` caused `VideoOut: flip queue stayed full` on `r1755` and was reverted in `deb25504dc`; kept zero-alloc `handOverShape`, `NativeImageHandle()` (`C11b`), and `OverlappingInto` (`C11c`).
- `rt-r1756`: `on-a` p50 **57.6 ms** / p90 **66.6 ms** (`173/173/172`), `on-b` p50 **57.3 ms** (`169/174/173`), `on-sample` p50 **58.2 ms** (`171/173/170`, GPU `64.6%`, `record 40.83 ms`, `rc record` CPU busy **74–76%** down from 77–80%, `rc encoder` **48–49%** down from 51–53%, `rc lane 0` **36–39%** down from 40–41%).

### Cycle 12 (native `WaitOnAddress` / `futex` stage wakes + runtime AVX2 SIMD `PageTable` scans)

**C12a. Native `WaitOnAddress` (Windows) / `futex` (Linux) stage wakes** (`Waits.hpp`, `Waits.cpp`, `CommandEncoder.cpp`, `Front.cpp`, `APS5_RECODE_FUTEX_WAITS=0` off).
- Replace MinGW `libstdc++` `std::atomic::wait` / `notify_one` / `notify_all` mutex+condvar fallback in `CommandEncoder` and `Front` with OS-native `WaitOnAddress` / `WakeByAddressSingle` / `WakeByAddressAll` on Windows and `SYS_futex` on Linux.

**C12b. Runtime AVX2 SIMD `PageTable` scans** (`CpuCacheProfile.hpp`/`.cpp`, `PageTable.cpp`, `APS5_RECODE_SIMD=0` off).
- Add runtime-dispatched AVX2 `AllBytesEqual` and `AnyBitSet64` in `CpuCacheProfile` and use them in `PageTable::GpuWrittenIn`, `QuietIn`, and `TakeForGpu`.

**Cycle 12 outcome** (`3ddcf67eef`, retimed 11 Dec at `r1758`).
- `C12a` (`2a81a8648a`, `WaitOnAddress` stage wakes) stalled during beach load in `rt-r1757-on-a` 3/3 times (`[recode-resolve-after-record]`) and was reverted in `fad7a3a5ec`.
- `C12b` (`3ddcf67eef`, `r1758`) passed 36/36 `ctest`, kept `check_conventions.py` at 84 findings, and reached beach on `on-a` (p50 **59.0 ms**, p90 **70.4 ms**, `168/168/158`) and `on-b` (p50 **58.7 ms**, p90 **70.7 ms**, `169/169/170`, `resolve 57.00 ms`, `record 40.88 ms`, write faults `291.4`, 0 crashes / 0 device losses); `on-sample` stayed on the main menu 3/3 cleanly (`25.1-25.5 ms`).

### Cycle 13 (table rebind sampled-memo fast-path & SIMD `PageTable::NoDirtyIn`/`NoFaultsIn`)

**C13a (reverted).** `VK_KHR_shader_subgroup_uniform_control_flow` (`eabc42c452`) was retimed at `r1759` and reverted in `2b819183c3` after triggering `FirstLight007.exe+0x17bd927` loading crashes (3 crashes in 6 attempts) with no GPU busy reduction.

**C13 (shipped, `fc77f5c36e`).** `DrawRecorder.cpp` & `PageTable.cpp`:
- Extract `trySampledMemoHit` from `ownedSampledSlot` and check it BEFORE `overwrittenShapeKept` in `prepareGpuImages` so table rebind memo hits skip `Images::KeyOf` + `overwrittenShapes` lookup.
- Add runtime AVX2 `CpuCacheProfile::AnyBitSet64` scans to `PageTable::NoDirtyIn` and `PageTable::NoFaultsIn`.

**Cycle 13 outcome** (`fc77f5c36e`, retimed 11 Dec at `r1760`, 3/3 runs passed on attempt 1/3, 0 crashes, 0 device losses).
- `rt-r1760`: `on-a` p50 **59.0 ms** / p90 **70.9 ms** (`168/170/169`, GPU `65.4%`, `record 40.30 ms`, `host copy 50.43 ms`), `on-b` p50 **58.4 ms** / p90 **70.4 ms** (`168/173/159`, GPU `63.7%`, `record 44.30 ms`, `host copy 50.75 ms`), `on-sample` p50 **58.6 ms** / p90 **68.9 ms** (`171/172/170`, GPU `63.4%`, `record 42.53 ms`, `host copy 50.30 ms`).
- `rebind(hit)` cut >2x from **147.8 ms -> 62.3–66.4 ms**, `table(rebind)` **290.6 -> 208.8–223.8 ms**, `deferred images` **657.0 -> 585.5 ms**, `dirtyCheck` **33.8 -> 26.9 ms**.

### Cycle 14 (hoisted `faultHandle`/dynamic bindings, single `KeyOf` on rebind miss, unordered tally maps)

**C14a.** Hoist `faultHandle` across sets in `tryReuseStaticSet` and `writeSet`, and reuse collected dynamic `Words` bindings when `tryReuseStaticSet` succeeds instead of rescanning `draw.layout.bindings` (`DrawRecorder.cpp`).

**C14b.** Switch `shapeHandOvers`, `writeBacksByAsk`, and `sampledCreations` from `std::map` to `std::unordered_map`, and format `writeBacksByAsk` keys into a stack `char[256]` buffer (`DrawRecorder.cpp`).

**C14c.** Share a single `Images::KeyOf` decode between `overwrittenShapeKept` and `ownedSampledSlot` on table rebind misses (`DrawRecorder.cpp`).

**Cycle 14 outcome** (`aac198813c`, retimed 11 Dec at `r1761`, 3/3 passed, 0 crashes, 0 device losses).
- `rt-r1761`: `on-a` p50 **58.6 ms** / p90 **68.8 ms** (`168/170/172`, GPU `64.6%`, `record 41.76 ms`, `host copy 49.35 ms`), `on-b` p50 **58.5 ms** / p90 **70.9 ms** (`166/168/171`, GPU `63.8%`, `record 40.02 ms`, `host copy 49.96 ms`), `on-sample` p50 **61.1 ms** / p90 **71.6 ms** (`164/158/163`, GPU `63.9%`, `record 42.71 ms`, `host copy 50.75 ms`, write faults `398.2/frame`).
- `known(sets)` cut `295.5–302.9 -> 274.7–282.0 ms`, `storage` `479.2–482.8 -> 439.8–466.7 ms`, `owned record` `none or handed over` `301 -> 266 ms`.

### Cycle 15 (concurrent settle-queue fence waits, batched read-back copies, deeper async read-back ring)

**C15a.** Unlock `*c.settleQueueMutex` across `vkWaitForFences` in `ResidencyService::PollReadBack` and `ResidencyService::readOnSettleQueue`, using a pooled `settleFreeFences` list for synchronous read-backs so parked fault handlers and `rc host copy` do not serialize on `settleQueueMutex` (`ResidencyService.hpp`, `ResidencyService.cpp`).

**C15b.** Batch consecutive same-handle `vkCmdCopyBuffer` regions in `SubmitReadBack` and `readOnSettleQueue` (`ResidencyService.cpp`).

**C15c.** Double `MaxAsyncReadBacks` (`8 -> 16`) and `hostCopyLoop` in-flight cap (`6 -> 12`) (`ResidencyService.hpp`, `DrawRecorder.cpp`).

**Cycle 15 outcome** (`8205ca355b`, retimed 11 Dec at `r1762`, 3/3 passed on attempt 1/3, 0 crashes, 0 device losses).
- `rt-r1762`: `on-a` p50 **59.7 ms** / p90 **73.7 ms** (`168/167/167`, GPU `65.2%`, `record 40.88 ms`), `on-b` p50 **93.1 ms** (commit spike `19,125 MiB`), `on-sample` p50 **58.5 ms** / p90 **70.7 ms** (`173/172/174`, GPU `62.6%`, `resolve 50.88 ms`, `record 41.09 ms`, `fault handler 21.78 ms` down from `27.45 ms` in `r1761`, `-20.7%`).

### Cycle 16 (owner==0 seqlock skip in `Events::ChangedSince`, inline `thread_local StripedCount`, read-back commit cap)

**C16a.** In `ChangeLog::ChangedSince`, when `owner == 0u`, skip the seqlock `read(blk)` / `read(bkt)` calls and return `true` directly on `epoch > stamp` (`Events.cpp`).

**C16b.** Inline `StripedCount::Stripe()` in `Events.hpp` with a once-per-thread `thread_local` slot index across `Stripes = 32` (`Events.hpp`, `Events.cpp`).

**C16c.** Tighten async read-back in-flight staging caps (`MaxAsyncReadBacks = 12`, `hostCopyLoop` in-flight cap `8`) to curb commit spikes (`ResidencyService.hpp`, `DrawRecorder.cpp`).

**Cycle 16 outcome** (`522a3eb94e`, retimed 11 Dec at `r1763`, confirmation run 3/3 passed on attempt 1/3, 0 crashes, 0 device losses).
- `rt-r1763`: `on-a` p50 **58.6 ms** / p90 **71.9 ms** (`173/177/174`, GPU `60.9%`, `resolve 51.73 ms`, `record 39.91 ms`, private `16,386 MiB`), `on-b` p50 **58.4 ms** / p90 **70.2 ms** (`172/173/173`, GPU `63.2%`, `resolve 53.85 ms`, `record 40.46 ms`, private `16,498 MiB`); `on-sample` hit 007's occasional 48M-entry bindless table load (`p50 97.1 ms`, `table memo 692 MiB`, `fault handler 21.29 ms`). Earlier `rt-r1763-on-b` recorded `record 38.38–38.67 ms` (`record emit 6.87 ms`, `177 frames/10 s`).

### Cycle 17 (`bindTableImages` single `TableReaper` enqueue, owner-block reserve, incremental `hasUnowned`)

**C17a.** Coalesce `ownerBlockRetired` and old `entry.bound` into a single `tableReaper().Enqueue(...)` call per `bindTableImages` build (`DrawRecorder.cpp`).

**C17b.** Reserve `blockOwners` to exact block span and incrementally update `entry.hasUnowned` over `rebind` positions when `!fresh && !rebased && !entry.hasUnowned` (`DrawRecorder.cpp`).

**Cycle 17 outcome** (`f4f0bf8a5f`, retimed 11 Dec at `r1764`, 3/3 passed on attempt 1/3, 0 crashes, 0 device losses).
- `rt-r1764`: `on-a` p50 **59.6 ms** / p90 **71.0 ms** (`170/168/169`, GPU `64.7%`, `resolve 54.18 ms`, `record 41.44 ms`, private `16,784 MiB`), `on-b` p50 **60.9 ms** / p90 **71.7 ms** (`168/167/162`, GPU `64.1%`, `resolve 64.14 ms`, `record 41.53 ms`, private `16,684 MiB`), `on-sample` p50 **59.8 ms** / p90 **72.2 ms** (`167/164/168`, GPU `61.6%`, `resolve 54.79 ms`, `record 42.08 ms`, private `17,264 MiB`).
- `table(build)` cut from `195.9–216.1 ms` (`r1761`) -> **173.0–189.5 ms**.

### Cycle 18 (`drawInput` owned-span cache & zero-allocation `mergeInputsInto`)

**C18a.** Add a 4,096-entry direct-mapped `thread_local` owned-span cache in `drawInput` (keyed by `address`, `bytes`, `device`, `Removals()`, `Frame()`, and `GuestAllocationsGeneration`) to skip `DirectMemoryAliased` + `RouteMemory::ServeOwned` on repeat vertex/index reads (`DrawRecorder.cpp`).

**C18b.** Replace `mergeInputs` returning a fresh `std::vector` with `mergeInputsInto` using a 32-element stack order array and `inputUnionsScratch` (`DrawRecorder.cpp`).

**Cycle 18 outcome** (`9bb19d0596`, retimed 11 Dec at `r1765`, 3/3 passed on attempt 1/3, 0 crashes, 0 device losses).
- `rt-r1765`: `on-a` p50 **56.0 ms** / p90 **68.4 ms** (`177/176/172` — new best p50/presents!, GPU `63.3%`, `resolve 54.29 ms`, `record 41.29 ms`, private `16,971 MiB`), `on-b` p50 **58.4 ms** / p90 **70.5 ms** (`163/172/173`, GPU `64.5%`, `resolve 52.59 ms`, `record 39.81 ms`, private `16,839 MiB`), `on-sample` p50 **59.3 ms** / p90 **72.8 ms** (`172/169/170`, GPU `62.6%`, `resolve 53.66 ms`, `record 41.69 ms`, private `16,872 MiB`).
- `inputs` cut `-77.6 ms / -23.2%` (`334.6 -> 257.0 ms`).

### Cycle 19 (direct-mapped `vertexInputCache` & `unclampedInputEnd` allocation cache)

**C19a.** Add a 512-entry direct-mapped `vertexInputCache` on `Recorder` keyed by attribute format/stride/flags so repeat draws skip `BuildVertexInputLayout` heap allocations and per-attribute `DecodeVertexFormat` (`DrawRecorder.cpp`).

**C19b.** Add a 256-entry `thread_local` allocation-lookup cache in `unclampedInputEnd` keyed by `GuestAllocationsGeneration` (`DrawRecorder.cpp`).

**Cycle 19 outcome** (`e9e0872baf`, retimed 11 Dec at `r1766`, 3/3 passed on attempt 1/3, 0 crashes, 0 device losses).
- `rt-r1766`: `on-a` p50 **57.6 ms** / p90 **72.8 ms** (`174/177/162`, GPU `65.0%`, `record 39.49 ms`, private `16,687 MiB`), `on-b` p50 **57.2 ms** / p90 **70.5 ms** (`154/171/175`, GPU `64.6%`, private `16,948 MiB`), `on-sample` p50 **57.9 ms** / p90 **70.8 ms** (`156/172/174`, GPU `62.9%`, `resolve 51.71 ms`, `record 40.63 ms`, `host copy 49.62 ms`, `fault handler 21.78 ms`, private `16,895 MiB`).
- `inputs` dropped `257.0 -> 229.7 ms` (`-27.3 ms / -10.6%`; total `-104.9 ms / -31.4%` across Cycles 18–19).

### Cycle 20 (cross-pass target cache & `MetadataClears::NoteTarget` fast path)

**C20a.** Add a 32-entry `crossPassTargets` cache on `DrawRecorder` keyed by `fingerprint`, `surfaceRetirements`, `depthGeneration`, `colors`, and `depth`, reusing `targetRecords`, `views`, and `depthRecord` across render-pass breaks while still running `MetadataClears::NoteTarget`, `RefreshIfChanged`, `applyMetadataClear`, and `prepareDepth` (`DrawRecorder.cpp`).

**C20b.** Return early in `MetadataClears::NoteTarget` when the target entry already exists with identical `bytes`, `dcc`, `dccKeys`, `cmask`, `cmaskBytes`, `format`, `elementBytes`, `alphaOnMsb`, and `clearWords` and no `earlyWrites` are pending (`MetadataClears.cpp`).

**Cycle 20 outcome** (`f7b0feca08`, retimed 11 Dec at `r1767`).
- `rt-r1767-on-a`: p50 **58.0 ms** / p90 **70.8 ms** (`176/178/148`, GPU `64.1%`, `resolve 51.33–67.00 ms`, **`record 36.86–37.80 ms` — new all-time best**, down `-2.7 to -3.8 ms` from `r1766`, `host copy 48.91–49.79 ms`, private `16,677 MiB`, VRAM `8,636 MiB`); `draw body 3424.0 ms` (`-515.6 ms / -13.1%`), `target memo` misses `21,828 -> 12,403`. (`rt-r1767-on-b` and `rt-r1767-on-sample` stayed on main menu cleanly due to auto-clicker timing.)

### Cycle 21 (per-record target cache retirement & `Words` ring deduplication)

**C21a.** Add `DepthRecord::MarkRetired()` / `Retired()` (`DepthRecords.hpp`/`.cpp`) and replace global `surfaceRetirements`/`depthGeneration` eviction in `crossPassTargetsFromCache` with per-entry retirement checks so unrelated surface/depth retirements do not flush all 32 cached targets (`DrawRecorder.cpp`).

**C21b.** Add a 64-entry batch-local `wordsRingCache` in `DrawRecorder::writeWordsToRing` (`<= 512 B`) to reuse identical `Words` ring allocations within the same batch (`DrawRecorder.cpp`).

**Cycle 21 outcome** (`a37427bab7`, retimed 11 Dec at `r1768`, 3/3 passed cleanly, 0 crashes, 0 device losses).
- `rt-r1768-on-a`: p50 **56.7 ms** / p90 **70.3 ms** (`180/178/177` — new best presents/10 s!, GPU `63.4%`, `resolve 54.88 ms`, `record 37.38 ms`, `host copy 48.99 ms`, private `17,020 MiB`, VRAM `8,655 MiB`).
- `rt-r1768-on-b`: p50 **58.1 ms** / p90 **74.9 ms** (`175/176/176`, GPU `64.2%`, `resolve 57.13 ms`, `record 39.26 ms`, `host copy 49.56 ms`, private `17,287 MiB`, VRAM `9,190 MiB`).
- `rt-r1768-on-sample`: p50 **56.6 ms** / p90 **71.5 ms** (`178/179/175`, GPU `64.2%`, `resolve 56.76 ms`, `record 38.84 ms`, `host copy 49.13 ms`, `fault handler 20.61 ms` on `283.9` write faults, private `16,512 MiB`, VRAM `8,660 MiB`).
- `target memo` misses dropped `21,828 -> 12,403 -> 9,227` (`r1766 -> r1767 -> r1768`).

### Cycle 22 (inline `DepthRecords::OverlappingIn` & flat `DepthRecords` HTILE spans)

**C22a.** Inline `DepthRecords::OverlappingIn` under a single `indexExtents()` pass with hoisted `[frontBegin, backReach)` bounds and direct `seenOrders` insertion (`DepthRecords.cpp`).

**C22b.** Flatten `DepthRecords` HTILE bounds into `htileSpans` with `[minHtile, maxHtile)` early-out and add a 512-entry O(1) `earlyGpuHtileQuick` deduplication cache in `recordEarlyGpuHtileWrite` (`DepthRecords.hpp`/`.cpp`).

**Cycle 22 outcome** (`23cee60b6f`, retimed 11 Dec at `r1769`, warm 3/3 passed cleanly, 0 crashes, 0 device losses).
- `rt-r1769-on-a`: p50 **56.8 ms** / p90 **72.3 ms** (`176/175/176`, GPU `63.4%`, `resolve 50.35 ms`, `record 39.24 ms`, `host copy 49.29 ms`, private `16,979 MiB`, VRAM `8,634 MiB`).
- `rt-r1769-on-b`: p50 **57.5 ms** / p90 **75.4 ms** (`176/178/178`, GPU `63.6%`, `resolve 52.63 ms`, `record 37.93 ms`, `host copy 49.51 ms`, private `16,990 MiB`, VRAM `8,523 MiB`).
- `rt-r1769-on-sample`: p50 **56.7 ms** / p90 **72.5 ms** (`178/175/177`, GPU `63.0%`, `resolve 52.73 ms`, `record 39.07 ms`, `host copy 50.00 ms`, `fault handler 22.67 ms` on `368.4` write faults, private `16,336 MiB`, VRAM `8,420 MiB`); `write-backs for readers` dropped `194.0–195.7 -> 169.3 ms`.

### Cycle 23 (POD keys for `shapeHandOvers` & `writeBacksByAsk`)

**C23a.** Replace `std::string` keys + `snprintf` in `totals.shapeHandOvers` with POD `ShapeHandOverKey` structs in `handOverForWriters` and `ownedRecord`, formatting only the top 8 entries at report time (`DrawRecorder.cpp`).

**C23b.** Replace `std::string` keys + `snprintf` in `totals.writeBacksByAsk` with POD `WriteBackAskKey` structs in `handOverShape`, formatting only the top 40 entries in `writeBacksByAskText()` (`DrawRecorder.cpp`).

**Cycle 23 outcome** (`8b5f141267`, retimed 11 Dec at `r1770`, 3/3 passed cleanly, 0 crashes, 0 device losses).
- `rt-r1770-on-a`: p50 **58.2 ms** / p90 **71.4 ms** (`175/174/160`, GPU `64.0%`, `resolve 77.31 ms`, `record 38.83 ms`, `host copy 49.65 ms`, private `16,907 MiB`, VRAM `8,522 MiB`).
- `rt-r1770-on-b`: p50 **56.9 ms** / p90 **70.6 ms** (`177/178/170`, GPU `64.6%`, `resolve 61.70 ms`, `record 38.49 ms`, `host copy 49.46 ms`, private `16,730 MiB`, VRAM `8,532 MiB`).
- `rt-r1770-on-sample`: p50 **58.7 ms** / p90 **72.1 ms** (`169/173/173`, GPU `64.2%`, `resolve 53.59 ms`, `record 40.52 ms`, `host copy 51.30 ms`, `fault handler 24.87 ms` on `441.0` write faults, private `16,793 MiB`, VRAM `8,516 MiB`); `dispatch pre 786.7 -> 745.0 ms`, `deferred 642.1 -> 592.5 ms`, `storage 469.3 -> 452.0 ms`, `sampled 220.6 -> 188.3 ms`.

### Cycle 24 (eliminate redundant `PageTable` scans in `serveKnownBuffers` / `copyKnownBuffer` & enlarge `copiedKnownCache`)

**C24a.** Propagate `checkedReadable` and `checkedNotOwned` from `copyKnownBuffer` into `ringCopy` so `rangeReadableCached` and `NoGpuOwnedIn` are not re-evaluated (`DrawRecorder.cpp`).

**C24b.** Propagate `GpuWrittenIn` refusal out of `copyKnownBuffer` to `serveKnownBuffers` so `serveKnownBuffers` skips a redundant `GpuWrittenIn(address, reach)` scan (`DrawRecorder.cpp`).

**C24c.** Hoist `AnyStream()` out of the `serveKnownBuffers` loop and guard `copiedInput`'s `StreamIn` check with `AnyStream()` (`DrawRecorder.cpp`).

**C24d.** Enlarge `copiedKnownCache` from 2,048 to 8,192 entries (`DrawRecorder.cpp`).

**Cycle 24 outcome** (`b1c2a6e893`, retimed 11 Dec at `r1771`, warm 3/3 passed on attempt 1/3, 0 crashes, 0 device losses).
- `rt-r1771-on-a`: p50 **56.8 ms** / p90 **70.1 ms** (`172/177/152`, GPU `64.1%`, `resolve 78.75 ms`, `record 39.30 ms`, `host copy 49.42 ms`, private `16,848 MiB`, VRAM `9,130 MiB`).
- `rt-r1771-on-b`: p50 **55.6 ms** / p90 **72.1 ms** (`177/180/179`, GPU `64.2%`, `resolve 47.76 ms`, `record 39.04 ms`, `host copy 48.82 ms`, private `16,951 MiB`, VRAM `8,353 MiB`).
- `rt-r1771-on-sample`: p50 **55.4 ms** (**new all-time best!**) / p90 **71.3 ms** (`152/180/179`, GPU `62.4%`, `resolve 51.69 ms`, `record 39.20 ms`, `host copy 48.52 ms`, `fault handler 22.00 ms` on `323.1` write faults, private `17,127 MiB`, VRAM `8,491 MiB`).

### Cycle 25 (flatten `SurfaceTable::GpuNewerOverlappingIn` with prefix-max interval scan)

**C25a.** Add `newerFlat` (`std::vector<StaleSpan>`) and `newerFlatDirty` to `SurfaceTable` (`Images.hpp`/`.cpp`), marking dirty on `newer`/`gpuNewer`/`seeded`/`retired` mutations and replacing the O(N*M) `newer` scan in `GpuNewerOverlappingIn` with a sorted prefix-max `upper_bound` interval scan.

**Cycle 25 outcome** (`7786c99e80`, retimed 11 Dec at `r1772`, 3/3 passed on attempt 1/3, 0 crashes, 0 device losses).
- `rt-r1772-on-a` (`cold=1`): p50 **57.5 ms** / p90 **73.4 ms** (`176/168/177`, GPU `62.4%`, `resolve 51.16 ms`, `record 39.43 ms`, `host copy 49.01 ms`, private `16,614 MiB`, VRAM `8,635 MiB`).
- `rt-r1772-on-b`: p50 **55.9 ms** / p90 **70.4 ms** (`177/179/179`, GPU `63.7%`, `resolve 55.88 ms`, `record 38.50 ms`, `host copy 48.75 ms`, private `16,834 MiB`, VRAM `8,541 MiB`).
- `rt-r1772-on-sample`: p50 **58.6 ms** / p90 **71.2 ms** (`174/176/172`, GPU `62.7%`, `resolve 53.70 ms`, `record 40.24 ms`, `host copy 50.11 ms`, `fault handler 25.08 ms` on `489.9` write faults, private `16,691 MiB`, VRAM `8,401 MiB`); `deferred images 683.2 -> 605.4 ms`, `storage 475.6 -> 434.4 ms`, `dispatch deferred 644.7 -> 594.4 ms`, `table(rebind) 266.3 -> 193.7 ms`.

### Cycle 26 (deduplicate `LearnedKnownPath` and `PageTable`/`GpuWritten` checks in `replayKnownBuffers`)

**C26a.** Cache `LearnedKnownPath` in a 32-entry stack array in `replayKnownBuffers`, hoist `AnyStream()`, and propagate `pendingHint` and `knownNotOwned` into `copyKnownBuffer` (`DrawRecorder.cpp`).

**C26b.** Propagate `pendingHint` from `serveKnownBuffers` into `copyKnownBuffer` when `knownPendingFromGuest()` checked `gpuPending` (`DrawRecorder.cpp`).

**Cycle 26 outcome** (`187d55f418`, retimed 11 Dec at `r1773`).
- `rt-r1773-on-a` (`cold=1`, attempt 1/3): p50 **54.5 ms** / p90 **65.7 ms** (**`183/160/183`** presents/10 s — new all-time best p50 & peak presents), GPU `64.1%`, `resolve 51.68–84.51 ms`, `record 39.75–40.84 ms`, `host copy 47.29–48.01 ms`, `fault handler 22.58 ms`, private `16,235 MiB`, VRAM `8,488 MiB`.
- `rt-r1773-on-b` stayed on the main menu/load (`onBeach=False`, `p50 ~24 ms`) across 3/3 attempts so `on-sample` did not run.

### Cycle 27 (`ReadLists` & `LanePlans` 16-way + moved-image cloning)

**C27a.** Widen `LanePlans::Ways` and `ReadLists::Ways` `4 -> 16`, `LanePlans::IdleFrames` and `RecordPlans::IdleFrames` `8 -> 60`, `ReadLists::MaxReads` `256 -> 512`, and sort `Lookup` hits by recency (`LanePlans.hpp`/`.cpp`, `RecordPlans.hpp`, `ReadLists.hpp`/`.cpp`).

**C27b.** Allow `Role::Image` (`dword <= 1`) patching in `ReadLists::Apply`, add `allowImageMove` + `RunState::imageMoved` and `ReadLists::CloneWithState` so `Programs::materializeStage` clones moved-image `ReadList`s for `LanePlans` instead of recompiling (`ReadLists.hpp`/`.cpp`, `Programs.cpp`, `UnifiedReadList.cpp`).

**Cycle 27 outcome** (`dffe42a89f`, retimed 11 Dec at `r1774`, 3/3 beach runs passed, 0 crashes, 0 device losses).
- `rt-r1774-on-a`: p50 **58.1 ms** / p90 **71.3 ms** (`178/167/174`, GPU `65.2%`, `resolve 54.77 ms`, `record 38.88 ms`, `host copy 49.48 ms`, private `16,751 MiB`, VRAM `8,353 MiB`).
- `rt-r1774-on-b`: p50 **57.2 ms** / p90 **73.3 ms** (`122/128/178`, GPU `64.9%`, `resolve 47.99 ms`, `record 37.89 ms`, `host copy 48.70 ms`, private `16,780 MiB`, VRAM `8,427 MiB`).
- `rt-r1774-on-sample`: p50 **58.7 ms** / p90 **72.5 ms** (`171/174/173`, GPU `63.9%`, `resolve 50.38 ms`, `record 40.40 ms`, `host copy 50.21 ms` [`924.3 us x 54`], `fault handler 25.03 ms`, private `17,436 MiB`, VRAM `8,561 MiB`).
- **What moved:** `ReadLists` `image address moved` dropped **`194 -> 0/frame`**, `compiles` **`178 -> 32/frame` (-82%)**, `hits` **`635 -> 808/frame`**, `>256 reads` **`692 -> 0`**, `LanePlans` replay **`46.3% -> 49.5%`**, `read list key changed` **`7,270 -> 1,665`**, `stage without a read list` **`8,564 -> 1,655`**, `held` **`507 -> 970`**.
- **Diagnostic finding:** `read list` lookup time rose `1.11 -> 2.02 ms`, `Ways=16` / `IdleFrames=60` added `+745 MiB` private commit (`16,691 -> 17,436 MiB`), and `p50` did not drop because `rc builder 0/1` (25–26% busy) and `rc lane 0` (39–41% busy) are already 60–75% idle — the critical path is `RenderThread` (93%), `rc record` (74–79%), `host copy` (`49–50 ms` across 54 readbacks), and GPU (`64–65%`).

### Cycle 28 (Option B: `MEM_WRITE_WATCH` dirty tracking + cap trim)

**C28a.** Trim `LanePlans::Ways`/`ReadLists::Ways` `16 -> 8` and `LanePlans::IdleFrames`/`RecordPlans::IdleFrames` `60 -> 20` (`LanePlans.hpp`, `RecordPlans.hpp`, `ReadLists.hpp`), and promote `Protection::ReadOnly` re-arms on private `MEM_WRITE_WATCH` guest pages (`APS5_RECODE_WRITE_WATCH=0` opt-out) via `WindowsMappings::CoreWatchReset`/`CoreWatchPoll`, `PageTable` `watched` bitmaps, and `MemoryCore`/`MemoryCoreOwned` (`WindowsMappings.hpp`, `GuestArena.hpp`/`.cpp`, `PageTable.hpp`/`.cpp`, `MemoryCore.hpp`/`.cpp`, `MemoryCoreOwned.cpp`, `UnifiedPageTable.cpp`).

**Cycle 28 outcome** (`9706b7cd7d`, retimed 11 Dec at `r1775`, 3/3 beach runs passed, 0 crashes, 0 device losses).
- `rt-r1775-on-a`: p50 **57.4 ms** / p90 **69.7 ms** (`178/176/177`, GPU `64.4%`, `resolve 50.71 ms`, `record 39.50 ms`, `host copy 49.30 ms`, private `16,087 MiB`, VRAM `8,677 MiB`).
- `rt-r1775-on-b`: p50 **56.5 ms** / p90 **72.6 ms** (`176/177/178`, GPU `63.2%`, `resolve 49.37 ms`, `record 40.29 ms`, `host copy 49.49 ms`, private `16,644 MiB`, VRAM `8,498 MiB`).
- `rt-r1775-on-sample`: p50 **57.8 ms** / p90 **73.5 ms** (`157/178/175`, GPU `64.5%`, `resolve 47.49 ms`, `record 38.70 ms`, `host copy 49.25 ms` [`952.5 us x 52`], private `16,755 MiB`, VRAM `8,547 MiB`).
- **What moved:** `write faults` dropped **`448.5 -> 280.9/frame` (-37.4%)**, `protect calls` **`1,324.9 -> 835.8/frame` (-36.9%)**, `protection call` time **`4,623 -> 2,353 us/frame` (-49.1%)**, `fault handler` **`25.03 -> 20.61 ms/frame` (-17.6%)**, and private commit recovered `-681 MiB` (`17,436 -> 16,755 MiB`). Remaining `280.9` faults/frame are non-watchable shared views or pages demoted after 32 idle frames. Next: Cycle 29 (Option A: `host copy` / 50 ms readback stalls) then Cycle 30 (Option C: run-level record replay).

### Cycle 29 (Option A: Inline batch-end mirror readbacks)

**C29a.** Add `Recorder::OnBeforeSubmit` (`Graphics\include\Recorder.hpp`, `Graphics\src\Recorder.cpp`), `ResidencyService::RecordInlineReadBack`/`CompleteInlineReadBack` (`Unified\include\ResidencyService.hpp`, `Unified\src\ResidencyService.cpp`), and wire `APS5_RECODE_INLINE_READBACK` (on by default, `0` to disable) in `DrawRecorder::landWritesAfterBatch`/`hostCopyLoop` (`Unified\src\DrawRecorder.cpp`) so mirror-to-staging readback copies record inline at batch end instead of a post-batch `settleQueue` submit + fence wait.

**Cycle 29 outcome** (`5e1a55245e`, retimed 11 Dec at `r1776`, 3/3 beach runs passed, 0 crashes, 0 device losses).
- `rt-r1776-on-a` (`cold=1`, attempt 1/3): **p50 52.8 ms** (**new all-time best!**) / **p90 58.3 ms** (`149/179/177`, GPU `60.8%`, `resolve 65.70 ms`, `record 37.05 ms`, `host copy 9.16 ms` [`122.1 us x 75`], private `16,382 MiB`, VRAM `9,189 MiB`).
- `rt-r1776-on-b`: p50 **56.4 ms** / **p90 64.5 ms** (`169/167/160`, GPU `62.8%`, `resolve 75.76 ms`, `record 40.03 ms`, `host copy 10.78 ms` [`138.0 us x 78`], private `16,792 MiB`, VRAM `8,444 MiB`).
- `rt-r1776-on-sample`: p50 **57.5 ms** / **p90 66.3 ms** (`167/172/169`, GPU `59.5%`, `resolve 58.24 ms`, `record 41.50 ms`, `host copy 9.57 ms` [`122.3 us x 78`], `[recode-host-copy]` busy `8,775 -> 1,625–1,833 ms/10 s`, private `16,785 MiB`, VRAM `8,715 MiB`).
- **What moved:** `host copy` dropped **`49.25 -> 9.16–10.78 ms/frame` (-80.6%)** (`952.5 -> 122.1–138.0 us/call`), `p90` tail latency dropped **`69.7–73.5 -> 58.3–66.3 ms` (-7.2 to -11.4 ms)**, and `on-a` hit a new all-time best **`52.8 ms` p50**. Next: Cycle 30 (Option C: run-level record replay to cut `rc record` `37–41.5 ms`).

### Cycle 30 (Option C: Run-level record loop, lock-free `Progress`, & submission-level `consumeDirtyReads` dedup)

**C30a.** Make `RecordLoop::Progress` (`submission`/`offset`/`any`) lock-free atomic with `seq_cst` waiter fence, drain up to 16 same-submission operations per `runSharedThread` turn (`RecordLoop.cpp`), deduplicate `consumeDirtyReads` by `submission` on watched/busy pages, and cache `ShaderStoresThroughAddresses` per `RecompileResult*` (`DrawRecorder.cpp`).

**Cycle 30 outcome** (`e6d257ccf7`, retimed 11 Dec at `r1777`).
- `rt-r1777-on-a` (`attempt 2/3`): **p50 53.4 ms** / **p90 60.7 ms** (`184/184/154`, GPU `59.5%`, private `16,459 MiB`, VRAM `8,719 MiB`).
- `rt-r1777-on-b` (`attempt 1/3`): **p50 50.8 ms** (**new all-time best!**) / **p90 56.8 ms** (**`191/194/178`** presents/10 s = **19.4 fps**, GPU `58.9%`, `resolve 51.11 ms`, `record 39.55 ms`, `host copy 9.95 ms` [`118.6 us x 84`], `write faults 297.1`, `finishing an operation` `1,382 ms`, private `16,728 MiB`, VRAM `8,688 MiB`).
- `rt-r1777-on-sample` stayed on the main menu/load (`onBeach=False`, `p50 ~24.3–25.6 ms`) across 3/3 attempts (0 crashes / 0 fatal errors).

### Cycle 31 (Submission-scoped record fast paths & `Mapped`/`Owned` known-buffer replay)

**C31a.** Add submission-scoped consume dedup in `drawInput` and page-level submission dedup + raised `NoFaultsIn` pageLimit (`32768`) in `consumeDirtyReads`, submission-scoped `StreamScan` memo in `scanStreamPointers`, unaligned same-batch `notedWriteCache` in `mirrorKnownWrite`, and `KnownPath::Mapped`/`Owned` replay in `replayKnownBuffers` (`DrawRecorder.cpp`).

**Cycle 31 outcome** (`f4a40c16dc`, retimed 11 Dec at `r1778`, 3/3 beach runs passed, 0 crashes / 0 fatal errors).
- `rt-r1778-on-a` (`cold=1`, `attempt 1/3`): **p50 53.0 ms** / **p90 57.9 ms** (`177/170/185` presents/10 s, GPU `59.4%`, `resolve 67.75 ms`, `record 37.20 ms`, `host copy 9.10 ms`, private `16,627 MiB`, VRAM `8,559 MiB`).
- `rt-r1778-on-b` (`attempt 2/3`): **p50 51.1 ms** / **p90 55.2 ms** (**all-time best p90!** `176/126/192` presents/10 s, GPU `60.0%`, `resolve 59.12 ms`, **`record 35.82 ms`**, **`host copy 7.90 ms`**, private `17,144 MiB`, VRAM `8,602 MiB`).
- `rt-r1778-on-sample` (`attempt 2/3`): **p50 52.9 ms** / **p90 58.1 ms** (`175/187/187` presents/10 s, GPU `59.5%`, `resolve 56.63 ms`, `record 36.98 ms`, `host copy 9.79 ms`, private `16,441 MiB`, VRAM `8,642 MiB`).
- **What moved (`rt-r1778-on-b` vs `rt-r1777-on-b`):** `rc record` dropped **`39.55 -> 35.41–35.82 ms/frame` (-9.4% to -10.5%)**, `consumeIn` **`547.7 -> 230.2 ms` (-58%)**, `dispatch.decode and uploads` **`231.2 -> 109.4 ms` (-53%)**, `draw.uploads and stores` **`472.7 -> 320.4 ms` (-32%)**, `push and draw inputs` **`257.4 -> 163.7 ms` (-36%)**, `consumes for CPU-written mirror inputs` **`804,643 -> 661,666` (-17.8%)**, `derived on emitted known buffers` **`119,013 -> 59,907` (-50%)**, and `known.serve` **`809.8 -> 743.6 ms`**. Next: Cycle 32 (`r1779`: remaining `rc record` run-level replay for `dispatch.pre` / `deferred` / `storage` / `targets` & async pipeline / GPU work).

### Cycle 32 (`drawInput` pre-scan fast path, lazy `guardStream`, `notedWriteCache` 8192, & `dispatchPreSplit`)

**C32a.** Add pre-scan submission/epoch fast path in `drawInput` (`bytes > InputCopyLimitBytes`), make `guardStream` lazy on non-overlapping uses, widen `notedWriteCache` (`2048 -> 8192`), and add `dpre(guard, tape, wb, ho)` sub-timers to `[recode-sub-split]` (`DrawRecorder.cpp`).

**Cycle 32 outcome** (`2da216a091`, retimed 11 Dec at `r1779`, 3/3 beach runs passed on attempt 1/3, 0 crashes / 0 fatal errors).
- `rt-r1779-on-a` (`cold=1`, `attempt 1/3`): **p50 51.1 ms** / **p90 56.2 ms** (`170/188/192` presents/10 s, GPU `61.2%`, `resolve 56.81 ms`, `record 36.54 ms`, `host copy 8.30 ms`, private `16,881 MiB`, VRAM `8,646 MiB`).
- `rt-r1779-on-b` (`attempt 1/3`): **p50 50.4 ms** (**new all-time best p50!**) / **p90 56.5 ms** (`176/181/190` presents/10 s, GPU `59.0%`, `resolve 58.91 ms`, `record 36.60 ms`, `host copy 8.12 ms`, private `16,673 MiB`, VRAM `8,737 MiB`).
- `rt-r1779-on-sample` (`attempt 1/3`): **p50 53.2 ms** / **p90 58.8 ms** (`162/185/186` presents/10 s, GPU `58.8%`, `resolve 55.76 ms`, `record 37.41 ms`, `host copy 9.03 ms`, private `16,635 MiB`, VRAM `8,635 MiB`).
- **What moved:** `on-a` improved `53.0 -> 51.1 ms` (`p90 57.9 -> 56.2 ms`), `on-b` hit **all-time best `50.4 ms` p50**, and `dpre` revealed the exact `dispatch.pre` (`842.2 ms`) split: `guard 2.6 ms`, **`tape 301.9 ms`**, **`wb 270.1 ms`**, **`ho 235.6 ms`**. Next: Cycle 33 (`r1780`: cut `dispatch.pre` `tape`/`wb`/`ho` + `storage`/`deferred`).

### Cycle 33 (Lock-free `dispatch.pre` fast paths in `SurfaceTable` & `DepthRecords`)

**C33a.** Add zero-alloc `SurfaceTable::HasStaleOverlapping`/`HasGpuNewerOverlapping` + `newerCount` atomic gate (`Images.hpp`/`.cpp`, `RecordPlans::PreClear`), lock-free `[extentMin, extentMax)` bounds in `DepthRecords::OverlappingIn`/`OverlappingAspectsIn` (`DepthRecords.hpp`/`.cpp`), and `table->OccupiedIn` guards before `StaleOverlappingIn`/`GpuNewerOverlappingIn` in `writeBackForReaders`/`handOverForWriters` (`DrawRecorder.cpp`).

**Cycle 33 outcome** (`e3152557c1`, retimed 11 Dec at `r1780`, 3/3 beach runs passed, 0 crashes / 0 fatal errors).
- `rt-r1780-on-a` (`cold=1`, `attempt 1/3`): **p50 53.8 ms** / **p90 62.4 ms** (`76/180/115`, GPU `59.1%`, `record 37.89 ms`, `host copy 8.80 ms`, private `16,449 MiB`, VRAM `9,266 MiB`).
- `rt-r1780-on-b` (`attempt 1/3`): **p50 50.0 ms** (**new all-time best p50, peak `196` presents/10 s!**) / **p90 58.0 ms** (`160/196/162`, GPU `59.4%`, `record 39.02 ms`, `host copy 8.09 ms`, private `17,141 MiB`, VRAM `8,670 MiB`).
- `rt-r1780-on-sample` (`attempt 3/3`): **p50 50.6 ms** / **p90 58.2 ms** (`194/172/179` presents/10 s, GPU `60.9%`, `record 36.80 ms`, `host copy 7.50 ms`, private `16,888 MiB`, VRAM `8,804 MiB`).
- **What moved (`rt-r1780-on-b` vs `rt-r1779-on-b`):** `dpre.wb` dropped **`270.1 -> 218.8 ms` (-19%)**, `dpre.ho` **`235.6 -> 197.9 ms` (-16%)**, `draw.write-backs for readers` **`185.2 -> 154.5 ms` (-16.6%)**, and `on-b` hit **50.0 ms p50** (with `on-sample` at **50.6 ms**). Next: Cycle 34 (`r1781`: bigger architectural wins — GPU active time `~30 ms` & `resolve` `58–90 ms` + remaining `rc record` `36–39 ms`).

### Cycle 34 (Inline batch-end hot-page landing & 4 `rc builder` workers)

**C34a.** Add `MemoryCore::TakeHotPagesForBatch(batchSerial)` + `HasHotPages()` (`MemoryCore.hpp`, `MemoryCoreOwned.cpp`), wire `TakeHotPagesForBatch` into `landWritesAfterBatch` + `scheduleLandings` (`DrawRecorder.cpp`), and raise default `APS5_RECODE_POOL_WORKERS` from `2` to `4` (`Resolve.cpp`, `ENVIRONMENT.md`).

**Cycle 34 outcome** (`ca0d923a5f`, retimed 11 Dec at `r1781`, 3/3 beach runs passed, 0 crashes / 0 fatal errors).
- `rt-r1781-on-a`: **p50 51.8 ms** / **p90 56.5 ms** (`178/169/165`, GPU `61.4%`, `record 36.82 ms`, `host copy 11.15 ms`, private `16,490 MiB`, VRAM `8,515 MiB`).
- `rt-r1781-on-b`: **p50 51.4 ms** / **p90 56.3 ms** (`165/175/177`, GPU `60.7%`, `resolve 55.37 ms`, `record 36.81 ms`, `host copy 8.27 ms`, `record: asleep 584 ms`, private `17,063 MiB`, VRAM `8,414 MiB`).
- `rt-r1781-on-sample`: **p50 53.2 ms** / **p90 60.0 ms** (`185/185/155`, GPU `61.7%`, `record 38.59 ms`, `host copy 9.82 ms`, private `16,497 MiB`, VRAM `8,518 MiB`).
- **What moved & why `0x3f00000000` still parked:** `record: asleep` dropped `1,852 -> 584 ms` and `on-b` `resolve` dropped `90.08 -> 55.37 ms`, while `0x3f00000000` still parked `732` times because `OnBeforeSubmit` only runs when the batch submits (too late for `rc builder` reading `0x3f00000000` mid-batch / before submit). Next: Cycle 35 (`r1782`: investigate `RenderThread` 90–94% core bottleneck + GPU `~30 ms` active time + `rc record` `36.8 ms`).

### Cycle 35 (Default-on deferred encoder submits & restore 2 builder workers)

**C35a.** Enable `CommandEncoder::deferSubmits()` by default (`APS5_RECODE_ENCODER_SUBMIT=0` opt-out, `CommandEncoder.cpp`), restore `poolWorkers()` default to `2` (`Resolve.cpp`), and update `ENVIRONMENT.md` + `ENV-USAGE.md`.

**Cycle 35 outcome** (`c40386daa3`, retimed 11 Dec at `r1782`, 3/3 beach runs passed on attempt 1/3, 0 crashes / 0 fatal errors).
- `rt-r1782-on-a` (`cold=1`, `attempt 1/3`): **p50 51.8 ms** / **p90 56.3 ms** (`191/191/186` presents/10 s, GPU `63.2%`, `resolve 66.63 ms`, `record 37.35 ms`, `host copy 9.31 ms`, private `17,041 MiB`, VRAM `9,219 MiB`).
- `rt-r1782-on-b` (`attempt 1/3`): **p50 52.6 ms** / **p90 56.8 ms** (`189/185/143` presents/10 s, GPU `59.6%`, `resolve 93.05 ms`, `record 37.56 ms`, `host copy 8.66 ms`, private `17,336 MiB`, VRAM `8,593 MiB`).
- `rt-r1782-on-sample` (`attempt 1/3`): **p50 52.8 ms** / **p90 57.4 ms** (`187/159/188` presents/10 s, GPU `61.2%`, `resolve 61.78 ms`, `record 38.36 ms`, `host copy 10.32 ms`, private `17,054 MiB`, VRAM `8,542 MiB`).
- Next: Cycle 36 (`r1783`: deep dive into `RenderThread` 91–94% core bottleneck & GPU `~31 ms` active time).

### Cycle 36 (Narrow compute-to-compute barriers, fast `MirrorHost::WaitFor`, & `ChangeLog` serial gate)

**C36a.** Narrow compute-to-compute barriers (`VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT -> COMPUTE_SHADER_BIT`) when `runWasOpen` (`DrawRecorder.cpp`), spin-yield 64x before `100 us` sleep in `MirrorHost::WaitFor` (`MirrorHost.cpp`), and add `stamp >= serial` fast path in `ChangeLog::ChangedSince` (`Events.cpp`).

**Cycle 36 outcome** (`6d37ad7ff3`, retimed 11 Dec at `r1783`, 3/3 beach runs passed, 0 crashes / 0 fatal errors).
- `rt-r1783-on-a`: **p50 51.9 ms** / **p90 56.4 ms** (`147/174/123`, GPU `61.4%`, `record 35.95 ms`, `host copy 9.05 ms`, private `16,810 MiB`, VRAM `8,527 MiB`).
- `rt-r1783-on-b`: **p50 53.6 ms** / **p90 57.8 ms** (`188/149/179`, GPU `61.2%`, `record 38.55 ms`, `host copy 9.37 ms`, private `17,450 MiB`, VRAM `8,542 MiB`).
- `rt-r1783-on-sample`: **p50 52.9 ms** / **p90 58.6 ms** (`160/189/186`, GPU `60.8%`, `record 38.36 ms`, `host copy 9.25 ms`, private `17,492 MiB`, VRAM `9,064 MiB`).
- **Critical diagnosis:** Frame time is plateaued at `50–53 ms` because `RenderThread` (`92–94%` of a core) spends **`39.8%` self-time in `libkernel.prx` (`Time.cpp`)** and `~26%` in `FirstLight007.exe+0x15b7ff7` while GPU active time is `~31 ms`. Next: Cycle 37 (`r1784`: inspect `libkernel.prx!Time.cpp` + GPU `31 ms` bottleneck).

### Planned Cycles 13+ (hardware-adaptive GPU/CPU extensions, section 4.12)

All parts probe capability at boot, auto-enable when supported, log to `[recode-caps]` / `[recode-cpu-cache]`, and keep `APS5_RECODE_*=0` opt-outs:
- **Cycle 11 (Latency, copies & fault tax):**
  - **C11a:** ReBAR (`DEVICE_LOCAL | HOST_VISIBLE`) for non-sparse per-draw, stream-upload, and GPU image-table rings (`APS5_RECODE_REBAR_RINGS=0` off).
  - **C11b:** Dedicated async transfer queue (`VK_QUEUE_TRANSFER_BIT`) + `VK_KHR_timeline_semaphore` for `ResidentUploads` & `host copy` landings (`APS5_RECODE_ASYNC_TRANSFER=0` off).
  - **C11c:** Windows `MEM_WRITE_WATCH` (`GetWriteWatch`) on private singly-mapped tracked ranges, falling back to lock-free faults on Linux/shared mappings (`APS5_RECODE_WRITE_WATCH=0` off).
- **Cycle 12 (Record/encoder CPU & cold-start stalls):**
  - **C12a:** `VK_EXT_descriptor_buffer` on the replay tape (`APS5_RECODE_DESCRIPTOR_BUFFER=0` off).
  - **C12b:** `VK_EXT_shader_object` + `VK_EXT_extended_dynamic_state3` zero-stutter cold-start path while LTO GPL (`C5a`) builds in the background (`APS5_RECODE_SHADER_OBJECT=0` off).
  - **C12c:** `WaitOnAddress` (Windows) / `futex` (Linux) stage wakes (`APS5_RECODE_FUTEX_WAITS=0` off).
- **Cycle 13 (GPU 19 -> 14 ms & CPU micro-architecture):**
  - **C13a:** Subgroup uniformity (`VK_KHR_shader_subgroup_uniform_control_flow`, `OpGroupNonUniformBroadcastFirst`, `VK_KHR_shader_integer_dot_product`; `APS5_RECODE_SUBGROUP_UNIFORM=0` off).
  - **C13b:** Runtime-dispatched `AVX2` / `AVX-512` SIMD for diffs, key-word compares, and bitset scans (`APS5_RECODE_SIMD=0` off).
  - **C13c:** 2 MiB Large / Huge Pages (`MEM_LARGE_PAGES` / `MADV_HUGEPAGE`) for `PageTable`, `LanePlans`, and `RecordPlans` arenas (`APS5_RECODE_LARGE_PAGES=0` off).
- **Phase G (6.2, high-op scaling e.g. Yōtei):** GPU-driven multi-draw / indirect batching (`vkCmdDrawIndexedIndirectCount` / `VK_EXT_device_generated_commands`; `APS5_RECODE_MULTI_DRAW=0` off).

**Parked until 007 is at its target** (new picture faults go into the state section of
`CLAUDE.md`, not chased): LEGO B and C, FF A and the FF device loss at scene entry
(`archive\notes\PICTURE-FAULTS.md`); Yōtei indirect argument records clobbered (old C13 item 1);
staging-shadow and host-import fallbacks for known buffers (old C13 item 2); the 6-10 route unit
tests that fail on purpose-built surfaces (old C13 item 3); GPU device faults (about 1 run in 10);
the 007 fire plume and smoke missing at the beach (on and off alike). Candidates for cycle 3:
write faults at the beach (870 a frame, handler 23.8 ms a frame on game threads, off the frame's
path today) through write watching (`MEM_WRITE_WATCH`, `GetWriteWatch`, already in
`WindowsMappings`) instead of page protection, or stream memory that also serves mirror reads;
record parks on cold pipeline builds at loads (the 007 loading crash, 1 of the 2 all-on retime
runs); fused multiply-add on by default.

### 6.2 After 007: the other titles (phase G)

In the order Ghost of Yōtei, Age of Mythology, LEGO, FF Resonance, one title at a time, by impact
on frame time:
1. `debug-run.ps1 -Route full -ExistingPath log`; every `[recode-fatal]` reason is a build item.
2. Picture against an old-path clip of the same length; then the parked picture faults.
3. Stage costs per operation and per frame, replay hit rates, faults, GPU time per program,
   render size. Fix the largest cost, measure again.
4. Yōtei (6,400 operations a frame): split queues across lanes and runs across record threads if
   the single threads are over budget at the measured replay cost.
5. Pacing, game speed and the busiest guest thread (4.9).
6. Footprint against decision 12, remaining draw kinds, driver tests on the new core, and the
   existing backend no longer needed for the five titles.

### 6.3 Ray tracing (phase RT, after the base games)

- **RT1.** A downgrade kind for programs with a BVH intersect instruction; find which titles and
  modes use them.
- **RT2.** Picture and GPU time per program with the emulated walk (the reference).
- **RT3.** Recompiler pass that emits a ray query where the device has `VK_KHR_ray_query`.
- **RT4.** Acceleration structures from the guest's BVH data, refitted on the GPU, rebuilt on a
  write event, under the one ledger.
- **RT5.** Each ray-traced mode against RT2: picture, GPU time, frame time with render size.

### 6.3b Shapes no base title uses (phase U)

Counted or refused loudly today; start one when a title shows it. U1 multisampled rendering; U2
layered depth targets; U3 HTILE whose tiles disagree; U4 DCC keys that disagree; U5 indirect mesh
draws, mesh strips with primitive restart, emulated barycentrics on the mesh path, tessellation.

### 6.4 Phases in `progress.json`, and the targets to report against

| Phase | Covers | Targets (never a gate) |
|---|---|---|
| F | Cycles 1 and 2 (section 6.1) at the 007 beach | Lane 2.5 us a replayed operation and 6 ms a frame; record 2 us an operation plus 10 us a run, 8 ms a frame; builders misses only; GPU 14 ms a frame; our HLE on the render thread 3 ms a frame; fence waits under 5 ms a frame; 16.7 ms a frame |
| G | Section 6.2 | Each title at 16.7 ms or its own cap; footprint per decision 12 |
| RT | Section 6.3 (`kind: after`) | None set |
| U | Section 6.3b (`kind: after`) | None set |

Keep `progress.json` current: `current` is the phase in work, `"active": true` marks the step in
work, `next` names what follows. Step names start with their id (`F1 ...`).

## 7. What this can and cannot deliver

- Estimated end state at the 007 beach, all of F0 to F7: lane about 6 ms, builders a few ms, record
  about 8 ms, GPU 14 ms, our HLE on the game's thread about 3 ms; frame about 15-17 ms, set by the
  GPU. The replay costs per operation are estimates from `archive\notes\DESIGN-REPLAY.md` and
  `archive\notes\DESIGN-RECORD-TAPE.md` (lane 2-2.5 us, record 1-2 us plus run overhead), not measurements.
  Cycle 1 could not measure them: its plans hit too rarely (6.1).
- Risks:
  - Plan hit rates below the census. Measured in cycle 1: the lane replayed 3.3 % of operations
    and the record tape fully hit 0.3 % of draws and 1.3 % of dispatches, against 98 % of
    operations that repeat their structure. Cycle 2 closes the gaps found (control flow, image
    tables, indirect draws, run order). Until plans hit, their costs are paid for nothing (all on
    63.7 against 56.2 ms a frame).
  - Stream classification: a shader that reaches stream memory through an address the CPU did not
    resolve. F0's census and the demotion rule cover it; FF is the known case to test. At the 007
    beach no region qualified at all (section 10).
  - Replay correctness: decisions learned once and replayed. The verification frames are the
    guard.
  - The GPU: 14 ms needs about 5 ms off today's 19, and the largest single saving found so far
    (fused multiply-add) waits until cold pipeline builds stop parking the record thread at loads
    (the 007 loading crash, section 10).
  - Yōtei's operation count needs more than one lane and one record thread.
- It cannot make a title faster than its own guest threads (007: 6.7 ms of game code on the render
  thread) or its own shader work.

## 8. Not in this design

- GPU fetch of CPU-written data from the mirror (P1, blocked; stream memory replaces it).
- Releasing completions before the GPU has finished the work they vouch for.
- Descriptor reads, hash tables and miss rings on the GPU for CPU-written descriptors.
- Upscaling or frame generation as a way to reach a target; per-title game patches.
- A second shader recompiler.
- Changes to the relinker, kernel or libraries beyond the second view and framing.
- Running one guest queue on several host queues.

## 9. Code map

All paths under `wt-recode\core\`. Check them before relying on them.

| Subject | Files |
|---|---|
| The new core | `libs\prx\libSceAgcDriver\Unified\{include,src}` |
| Submit and front end | `Intake`, `Front`, `Decoder`, `Operation.hpp`, `PacketTable.hpp`, `SnapshotRing.hpp`, `SpscRing.hpp`, `Order` |
| Resolve, builders, commit | `Resolve`, `Programs`, `Templates`, `Heap`, `SlotRequests`, `Refill`, `TableMirror`, `TableResolutions` |
| SRT evaluation used by the capture | `shader\recompiler\Optimization\src\SrtWalker\` (`SrtDescriptorEvaluation`, `SrtWalker`, `SrtTape`) |
| Record | `RecordLoop`, `DrawRecorder`, `RecordDraw`, `RecordState`, `RecordQueue`, `CommandEncoder`, `RecordTape` (the plan census only) |
| Completions | `Releases`, `LabelTable`, `DriverFlips` |
| Memory core | `MemoryCore`, `MemoryCoreOwned`, `PageTable`, `Protector`, `GpuWritten`, `Events`, `RouteMemory` |
| Mirror | `Residency`, `VulkanResidency`, `ResidencyService`, `ResidentUploads`, `MirrorHost` |
| Images | `Images` (`SurfaceTable`), `ImagePool`, `VulkanImages`, `ImageDetile`, `DepthRecords` |
| Reports | `Downgrades`, `StageCosts`, `FrameTimeline`, `Reports`, `RecordVerify` |
| Offline replay of captured submissions (a test tool, not the replay of 4.2) | `Replay` |
| Samplers | `Execution\src\WorkerSampler.cpp` (`APS5_SAMPLE_LOOP`, `_LANE`, `_BUILDER`, `_COMMITTER`, `_HOST_COPY`, `_THREADS`, `_NAMED`) |
| Tests | `libs\prx\libSceAgcDriver\tests\Unified*.cpp`, `tests\cmake\agc_unified_*` |
| Guest memory, second view | `libs\prx\libSceAgcDriver\Execution\{include,src}\GuestMemory.*` |
| Host writes, fault entry, protection, mapping lock | `libs\prx\libc\src\GuestArena.cpp`, `libs\prx\libc\include\WindowsMappings.hpp` |
| Recompiler | `shader\recompiler\` |
| Relinker and red-zone framer | `relinker\` |

## 10. Measured facts

Numbers this design rests on. Add a row when a step measures something. Older rows are in
`archive\notes\RECODE-rev3.md` section 10.

| Fact | Value | Source |
|---|---|---|
| Cycle 12 retime, 007 beach (`r1758`, `3ddcf67eef`, empty Env) | `rt-r1758-on-a`: p50 59.0 ms, p90 70.4 ms (168/168/158); `rt-r1758-on-b`: p50 58.7 ms, p90 70.7 ms (169/169/170), resolve 57.00 ms, record 40.88 ms, host copy 49.15 ms, write faults 291.4 (handler 23.81 ms), 0 crashes / 0 device losses (`on-sample` stayed on main menu 3/3 cleanly) | `rt-r1758-on-a`, `rt-r1758-on-b`, 2026-12-11 |
|---|---|---|
| Cycle 11 retime, 007 beach (`r1756`, `deb25504dc`, 3-run on-only, empty Env) | `rt-r1756-on-a`: p50 57.6 ms, p90 66.6 ms (173/173/172), GPU busy 65.4 %, resolve 62.29 ms, record 40.40 ms, host copy 49.09 ms, peaks private 16,772 MiB, VRAM 8,771 MiB; `rt-r1756-on-b`: p50 57.3 ms, p90 68.6 ms (169/174/173), GPU busy 63.3 %, resolve 58.64 ms, record 41.83 ms, host copy 49.72 ms, peaks private 16,427 MiB, VRAM 8,592 MiB; `rt-r1756-on-sample`: p50 58.2 ms, p90 68.9 ms (171/173/170), GPU busy 64.6 %, resolve 60.67 ms, record 40.83 ms, host copy 48.33 ms, write faults 374.9 (handler 27.16 ms), `rc record` busy 74-76 %, `rc encoder` 48-49 %, `rc lane 0` 36-39 %, peaks private 16,801 MiB, VRAM 9,191 MiB | `rt-r1756-on-a`, `rt-r1756-on-b`, `rt-r1756-on-sample`, 2026-12-11 |
|---|---|---|
| Cycle 10 retime, 007 beach (`r1754`, `65572ef197`, 3-run on-only, empty Env) | `rt-r1754-on-a`: p50 57.6 ms, p90 71.2 ms (167/170/173), GPU busy 65.2 %, resolve 60.42 ms, record 39.70 ms, host copy 50.05 ms, peaks private 16,588 MiB, VRAM 8,495 MiB; `rt-r1754-on-b`: p50 58.8 ms, p90 70.4 ms (169/170/170), GPU busy 65.7 %, resolve 60.28 ms, record 39.83 ms, host copy 49.29 ms, peaks private 16,566 MiB, VRAM 8,752 MiB; `rt-r1754-on-sample`: p50 57.1 ms, p90 68.3 ms (175/175/175), GPU busy 63.7 %, resolve 68.78 ms, record 39.36 ms (-4.49 ms / -10.2%), host copy 49.82 ms, write faults 293.2 (handler 25.48 ms), `rc record` busy 77-80 %, `libstdc++` tree walk 2.2 %, peaks private 16,858 MiB, VRAM 8,700 MiB | `rt-r1754-on-a`, `rt-r1754-on-b`, `rt-r1754-on-sample`, 2026-12-11 |
|---|---|---|
| Cycle 9 retime, 007 beach (`r1753`, `61f14db99b`, 3-run on-only, empty Env) | `rt-r1753-on-a` (`on-a` retry): p50 64.9 ms, p90 74.4 ms, resolve 51.87 ms, record 49.62 ms, host copy 49.49 ms; `rt-r1753-on-b`: p50 63.4 ms, p90 69.1 ms (157/158/157), GPU busy 65.5 %, resolve 65.06 ms, record 47.91 ms, host copy 44.95 ms, peaks private 16,627 MiB, VRAM 8,480 MiB; `rt-r1753-on-sample`: p50 57.9 ms, p90 67.2 ms (170/166/170), GPU busy 62.2 %, resolve 49.07 ms, record 43.85 ms, host copy 44.89 ms, write faults 274.5 (handler 22.17 ms), peaks private 16,590 MiB, VRAM 9,128 MiB (`Runner::Step` 82.0 %, `Runs::Note` <0.5 %, `GuestRangeSet::Insert` 0.7 %) | `rt-r1753-on-a`, `rt-r1753-on-b`, `rt-r1753-on-sample`, 2026-12-10 |
|---|---|---|
| Cycle 8 retime, 007 beach (`r1752`, `d4943f3676`, 3-run on-only) | `rt-r1752-on-a`: p50 58.3 ms, p90 67.5 ms (166/156/171), GPU busy 65.4 %, resolve 46.21 ms, record 43.71 ms, host copy 46.51 ms, write faults 275.9, peaks private 16,502 MiB, VRAM 8,768 MiB. `rt-r1752-on-b`: p50 63.7 ms, p90 72.7 ms (155/154/156), GPU busy 66.4 %, resolve 52.15 ms, record 47.55 ms, host copy 48.65 ms, write faults 437.2, lane replay 46.2 %, record replay 12.36 ms, `record emit` 8.61 ms, peaks private 15,945 MiB, VRAM 8,666 MiB. `rt-r1752-on-sample`: p50 62.0 ms, p90 72.4 ms, GPU busy 65.8 %, resolve 51.03 ms, record 49.60 ms, host copy 46.72 ms, write faults 390.0 | `rt-r1752-on-a`, `rt-r1752-on-b`, `rt-r1752-on-sample`, 2026-12-10 |
|---|---|---|
| Cycle 7 retime, 007 beach (`r1750`, `49e0ed0ff7`, second runs) | all off (`rt-r1750-off-b`): p50 61.2 ms, p90 66.2 ms (161/161/161 frames/10 s), GPU busy 64.9 %, resolve 67.36 ms (35.2 us x 1,915), record 42.32 ms (22.1 us x 1,919), host copy 37.43 ms, write faults 357.0 (handler 24.78 ms), GPU-owned faults 31.86, peaks private 17,049 MiB, VRAM 7,813 MiB. All on (`rt-r1750-on-b` / `rt-r1750-on-sample`): p50 58.1 / 57.9 ms, p90 66.9 / 68.1 ms (171/171/170 / 169/169/171 frames/10 s), GPU busy 66.0 / 64.5 %, resolve 54.66 / 52.39 ms, record 43.58 / 43.87 ms, host copy 45.99 / 44.84 ms, write faults 348.7 / 329.1 (handler 26.04 / 22.66 ms), GPU-owned faults 3.69 / 3.76, peaks private 16,614 / 16,338 MiB, VRAM 8,504 / 8,539 MiB; lane replay 46.9 %, record replay 11.34 ms (13.7 us x 826), `record emit` 8.11 ms (13.5 us x 602) | `rt-r1750-off-b`, `rt-r1750-on-b`, `rt-r1750-on-sample`, 2026-12-10 |
| Sampled Cycle 7 all-on beach (`rt-r1750-on-sample`, 145-185 s) | `rc record` 91.1 % `Runner::Step` (`draw` 49.1 %, `recordWithSlots` 33.4 %; top self: `bindGpuImage` 1.6 %, `recordWithSlots` 1.6 %, `ChangedSincePrecise` 1.6 %, `ChangeLog::Note` 1.4 %, `bindTableImages` 1.4 %, `ServeOwned` 1.1 %, `serveKnownBuffers` 1.1 %, `StaleOverlappingIn` 1.1 %, `GuestRangeSet::Insert` 1.1 %, `commit` 1.1 %, `Overlapping` 1.0 %, `RecordPlans::Runs::Note` 1.0 %, `MetadataClears::noteWriteLocked` 0.9 %) | `rt-r1750-on-sample`, 2026-12-10 |
|---|---|---|
| Cycle 6 retime, 007 beach (`r1749`, `e879a73362`, second runs) | all off (`rt-r1749-off-b`): p50 54.6 ms, p90 60.8 ms (180-181 frames/10 s), GPU busy 65.2 %, resolve 53.21 ms (31.5 us x 1,690), record 39.61 ms (23.5 us x 1,686), host copy 34.54 ms, peaks private 17,363 MiB, VRAM 7,826 MiB. All on (`rt-r1749-on-b` / `rt-r1749-on-sample`): p50 59.1 / 57.4 ms, p90 67.9 / 68.9 ms (168-169 / 99-172 frames/10 s), GPU busy 61.2 / 64.7 %, resolve 60.25 / 60.86 ms, record 44.55 / 44.14 ms, host copy 48.30 / 47.77 ms, write faults 771.9 (handler 24.63 ms), GPU-owned faults 3.88, peaks private 16,276 / 16,303 MiB, VRAM 8,417 / 8,470 MiB; decode 5.14 ms, read list 1.23 ms, replay 4.06 ms, record replay 9.33 ms (31.4 %, tape draws full 12.9 %, dispatches full 39.0 %, emitted 404.6/frame, `record emit` 6.31 ms); stream active on 2 regions (`0x3501800000` 32.0 KiB/frame, `0x3501a00000` 196.2 KiB/frame, 388 copies / 228.2 KiB in 0.0 us) | `rt-r1749-off-b`, `rt-r1749-on-b`, `rt-r1749-on-sample`, 2026-12-10 |
|---|---|---|
| Cycle 5 retime, 007 beach (`r1748`, `1ad7f03ccb`, second runs) | all off (`rt5-off-b`): p50 57.9 ms, p90 64.5 ms (168-171 frames/10 s), GPU busy 64.5 %, resolve 57.44 ms, record 41.08 ms, host copy 36.25 ms, peaks private 17.32 GB, VRAM 7.96 GB. All on (`rt5-on-b`): p50 60.1 ms, p90 69.0 ms (163-166 frames/10 s), GPU busy 69.2 % (-15.2 % vs Cycle 4), resolve 63.59 ms, record 45.12 ms, host copy 47.66 ms (-16.7 ms vs Cycle 4), write faults 823.5 (handler 26.7 ms), GPU-owned faults 3.87, peaks private 16.45 GB, VRAM 8.61 GB; lane replay 45.8 %, tape draws full 27.1 %, dispatches full 37.6 %, emitted 581.7/frame (`record emit` 8.02 ms / 13.8 us); GPU image table (compute only): 30.6 misses/frame, 167 ring drains, 3 pass breaks | `rt5-off-b`, `rt5-on-b`, 2026-12-10 |
| Sampled Cycle 5 all-on beach (`rt5-on-sample`, 145-185 s) | `rc record` 70.0 % `Runner::Step` (`draw` 43.9 %, `recordWithSlots` 23.8 %; self: `bindTableImages` 2.3 %, `recordWithSlots` 1.1 %, `bindGpuImage` 1.0 %, `PointedRegions` 1.0 %, `ChangedSincePrecise` 1.0 %) | `rt5-on-sample`, 2026-12-10 |
| Cycle 4 retime, 007 beach (`r1745`, `7e9fece5a5`, second runs) | all off (`rt4-off-b`): p50 56.4 ms, p90 64.2 ms (173-175 frames/10 s), GPU busy 62.5 %, resolve 59.67 ms (32.0 us x 1,866), record 39.63 ms (21.3 us x 1,861), host copy 36.67 ms, peaks private 16.96 GB, VRAM 7.78 GB. All on (`rt4-on-b` / `rt4-on-sample`): p50 66.3 / 63.8 ms, p90 79.4 / 76.2 ms (147-156 frames/10 s), GPU busy 84.4 / 84.0 %, resolve 73.57 / 72.78 ms, record 42.15 / 39.35 ms (22.0 / 20.6 us), host copy 64.32 / 60.30 ms, write faults 892.6 / 839.1 (handler 39.3 / 38.3 ms), GPU-owned faults 3.9, peaks private 13.83 / 13.38 GB (-3.1 to -3.6 GB), VRAM 6.53 / 6.60 GB (-1.2 GB). All on adds decode 4.90-5.29 ms, read list 0.87-0.94 ms, replay 9.87-10.39 ms, record replay 17.71-19.74 ms (61.3 %), record emit 11.60-13.07 ms (14.1-15.2 us x 823-861); GPU image ring drains/switches dropped 6,388 / 6,282 -> 147 / 147 | `rt4-off-b`, `rt4-on-b`, `rt4-on-sample`, 2026-12-10 |
| Sampled Cycle 4 all-on beach (`rt4-on-sample`, 145-185 s, p50 63.8 ms) | `rc record` 72.0 % `Runner::Step` (`draw` 36.8 %, `recordWithSlots` 33.3 %, `dispatch` 28.2 %); `digestKnownBytes`, `ChangeLog::noteBucket`, and `guardStream` all eliminated from top-12 self profile (`ChangeLog::Note` 1.4 %, `ChangedSincePrecise` 1.2 %) | `rt4-on-sample`, 2026-12-10 |
| Cycle 3 retime, 007 beach (`r1744`, `76a7d1e425`, second runs) | all off (`rt3-off-b`): p50 61.4 ms, p90 66.5 ms (155-163 frames/10 s), GPU busy 64.4 %; all on (`rt3-on-a` / `rt3-on-b` / `rt3-on-sample`): p50 68.0 / 69.5 / 64.3 ms, p90 80.9 / 89.1 / 77.8 ms, GPU busy 82.6 / 83.1 / 83.0 %. All off against all on, a frame: resolve 60.52 against 57.50 / 46.63 / 58.52 ms, record 44.60 against 42.43 / 50.18 / 43.02 ms, host copy 35.12 against 60.18 / 61.85 / 60.64 ms, write faults 772.3 against 852.9 / 889.2 / 858.0 (handler 20.6 against 31.4 / 25.0 / 30.9 ms), GPU-owned faults 31.4 against 3.6-3.8; peaks private 17.4 against 13.2-13.3 GB (-4.1 GB), VRAM 7.9 against 6.3-6.5 GB (-1.4 GB). All on adds decode 4.96-5.24 ms, read list 0.80-0.86 ms, replay 10.53-11.47 ms (72.1 %), record replay 20.96-24.15 ms (64.7 %), record emit 14.12-16.98 ms (15.5-18.0 us x 894-944) | `rt3-off-b`, `rt3-on-a`, `rt3-on-b`, `rt3-on-sample`, 2026-12-10 |
| Cycle 3 replay, GPU image table & stream census (`r1744`, `rt3-on-a` / `rt3-on-b`) | C3a: GPU image pass breaks 2,019 -> 24-26 (`batch` 0, `check` 0, `slot change` 2-5, `miss` 20-24), 20,539 publications, 6,282 streamed ring switches. C3b: tape draws full 1.0 % -> 52.4-54.5 % (102k full, 38-43k partial), dispatches full 6.5 % -> 36.7-37.0 % (32-33k full), prepatched indirect 24,742 full / 6,114 partial / 0 ineligible; emitted 909-944 ops/frame (still deriving 186k known buffers, 231k inputs, 48k images). C3c: idle stream window collapsed 42.6 GiB / 1,930 gate checks -> 0.0 MiB / 0.0 in `rt3-on-a` (1 active 2.0 MiB region `[0x3508c00000 10.9 KiB/frame]` in `rt3-on-b`) | `rt3-on-a`, `rt3-on-b`, 2026-12-10 |
| Sampled Cycle 3 all-on beach (`rt3-on-sample`, 145-185 s, p50 64.3 ms) | `rc record` 79.5 % `Runner::Step` (`draw` 44.5 %, `recordWithSlots` 31.9 %, `dispatch` 27.8 %; self: `digestKnownBytes` 2.0 %, `ChangeLog::noteBucket`/`Note`/`ChangedSincePrecise` 4.8 %, `guardStream` 1.3 %); `lane` 66.0 % `DecodeSubmission` / 55.8 % `Resolver::Consume`; `builders` 85.6 % idle; `RenderThread` 47.5 % `sceKernelReadTsc` fence spin, ~46 % game code, 2.3 % write faults | `rt3-on-sample`, 2026-12-10 |
| Cycle 2 retime, 007 beach (`r1743`, `c5a551ea2b`, second runs) | all off (`rt2-off-1743-b`): p50 60.7 ms, p90 65.9 ms (161-165 frames/10 s), GPU busy 64.3 % (nvidia-smi); all on (`rt2-1743-on-b`): p50 63.9 ms, p90 75.3 ms (154-157 frames/10 s), GPU busy 83.8 %. All off against all on, a frame: resolve 59.4 against 63.3 ms (31.2 us x 1,901 against 117.5 us x 539), record 43.7 against 42.8 ms (23.0 against 22.2 us), host copy 35.6 against 59.8 ms, write faults 881 against 904 (handler 21.4 against 33.1 ms), GPU-owned faults 32.0 against 3.6; RenderThread 88-89 against 97 %, record 83-85 against 68-69 %, encoder 84-85 against 50-53 %, lane 37-40 against 47-49 %, builders 36-40 against 15-19 %; peaks private 17.1 against 13.2 GB (-3.9 GB), VRAM 7.9 against 6.5 GB (-1.4 GB). All on adds decode 4.86 ms, read list 0.79 ms, replay 10.53 ms (7.6 us x 1,392), record replay 20.53 ms (16.7 us x 1,230), record emit 1.33 ms | `rt2-off-1743-b`, `rt2-1743-on-b`, 2026-12-10 |
| Cycle 2 replay & GPU image table census (`r1743`, `rt2-1743-on-b`) | lane replay 72.1 % of draws and dispatches (214,441 of 297,402; 40,768 indirect draws replayed); record replay 63.7 % of operations (1,230/frame), tape draws full 1.0 % / partial 55.8 % / ineligible 16.7 % (34,085 prepatched indirect draws ineligible), dispatches full 6.5 % / partial 35.7 %, emitted 52.6/frame; GPU image table: 109,672 stages served, 49.8 misses/frame (5,384 after record changes, 1,034 new), 4,323 slots live, 0 evicted, 14,947 publications (~97/frame, each with `ALL_COMMANDS` barriers), 2,019 render-pass breaks (912 batch, 688 miss, 414 check), 5,516 streamed ring switches, 10,004 keys checked in stream order (9,631 current, 94,725 prepare fast); stream memory: 0 eligible regions at the beach | `rt2-1743-on-b`, 2026-12-10 |
| Sampled Cycle 2 all-on beach (`rt2-1743-on-sample`, 145-185 s, p50 63.2 ms) | record thread (`loop`) 20.7 % idle (`WaitForWake` 13.4 %) and 79.2 % `Runner::Step` (`draw` 43.2 % [`recordWithSlots` 31.9 %, `recordBound` 11.0 %, `bindDeferredImages` 7.5 %, `writeWordsToRing` 7.5 %, `prepareGpuImages` 5.3 %], `dispatch` 28.4 %; self: `ChangeLog::noteBucket`/`Note`/`ChangedSincePrecise` 4.6 %, `digestKnownBytes` 1.5 %, `guardStream` 1.0 %); lane ~58 % idle; builders 85.9 % idle (`SrtTape::Run` 23.1 %, `CopyGuestBytes` 21.4 %); `RenderThread` 46.1 % `sceKernelReadTsc` fence spin, 46.0 % game code, 3.2 % guest write faults | `rt2-1743-on-sample`, 2026-12-10 |
| Cycle 2 device loss fix (`c5a551ea2b`, `r1743`) | `DeviceTable::publish` wrote newly-inserted buckets through the CPU mapping (`writeBucket`) while earlier batches were in flight, exposing `UPDATE_AFTER_BIND` descriptor slots updated after those batches were submitted and causing 6/6 `read invalid at 0x86.../0x87...` faults. Streaming inserts when `CompletedThrough() + 1 < batch` eliminated the fault (0 device losses across `c2-all-k` 240 s and all `rt2-*-1743-*` runs) | `c2-all-k`, `rt2-*-1743-*`, 2026-12-10 |
| Cycle 1 retime, 007 beach (r1729, second runs) | all off: p50 56.2 ms (175-178 frames per 10 s), GPU busy 62.9 % (nvidia-smi); all on: 63.7 ms (155-157), 66.2 %. All off against all on, a frame: resolve 55-60 against 62-66 ms (28.7-31.6 against 33.5-35.8 us an operation), record 40.2 against 50.4 ms (21.0 against 26.3 us), host copy 34.8 against 42.1 ms, write faults 754 against 870 (handler 18.0 against 23.8 ms), GPU-owned faults 31 against 5.4; encoder 85-88 against 54-55 % of a core, render thread 89-90 against 96-97 %; peaks private 17.4 against 17.6 GB, VRAM 7.2 against 7.8 GB. All on adds the structural-key decode stage, 5.2 ms (1.2 us x 4,234) | `rt1-off-b`, `rt1-on-b`, 2026-12-10 |
| Cycle 1 replay census at the beach (all on, r1729) | lane replay 3.3 % of draws and dispatches (63 a frame, 12.5 us each in the stage counter); lane misses: no plan 79 %, GPU-written (indirect draws) 16.5 %, a read-list key word changed about 4 %; 2,425 of 3,280 stages a frame have no read list (since start: control flow 112,503, image tables 42,144); record tape full hits: draws 0.3 %, dispatches 1.3 % (tape misses "no lane plan" 98.4 % and 93 %); record replay 30 operations a frame at 17.8 us, emit 12 at 13.7 us | `rt1-on-b`, `c1-all-m` |
| GPU image table at the beach (cycle 1, compute stages only) | 26.2 misses a frame (a miss samples zero for one batch): 36 % after a record change, 64 % new or evicted keys, 0 refreshed in place; per 10 s 28,634 evictions of unused entries and 421 render-pass breaks for publication; `DeviceTable::Prepare` 4.6 % and `Directory::Bind` 1.6 % of the record thread, `Primer::Note` 1.4 % of the lane | `rt1-on-b`, `rt1-on-sample` |
| Stream memory at the beach (cycle 1) | 0 eligible regions: candidates refused for mirror reads (V# words embedded in the command-buffer ring), table or image reads and computed addresses; its checks (`StreamMemory::PointedRegions`, `guardStream`, `PageTable::StreamOrCandidateIn`) still take about 3.3 % of the record thread | `rt1-on-b`, `rt1-on-sample` |
| Sampled all-on beach (r1729; p50 98.1 ms with the sampler) | record thread the bottleneck, about 83 % busy: draws 51 %, dispatches 22 %, CPU image tables of draws (`bindTableImages`) 13.3 %; lane: image tables about a third (`PatchImageTables` 16 %, `TableResolutions::Find` 17 %), the decode stage is packet decoding (`DecodeState` 0.8 %); builders idle 72 %; the game's render thread spins on the TSC while it waits for our fences | `rt1-on-sample` |
| Beach device loss (cycle 1, r1728) | vector loads with stream memory and fast host writes lost the device 3 of 3 times, 190-310 s into the run. A V# embedded in the command-buffer ring was CpuClean while the mirror held an older lap of the ring: the busy-page rearm checked for a racing store with the epoch's cached hash result, so a store between the consume's hash and the protect was dropped, and vector loads turned the stale V# into a runaway loop. Fixed `45a4ace749` (r1729): that set and all on ran 475 s clean, 33,947 racing stores caught. Driver stores and device writes that settled dirty pages without upload were fixed with it; latent at the beach (0 such pages) | `c1-vsf-a` to `-d`, `c1-all-m` |
| 007 loading crash | RenderThread `+0x17bd927` / `+0x17bdb56`: the game waits at most 2 s for the fence of a GPU-written virtual-texture feedback list, then reads it anyway; when our record thread is parked on cold pipeline builds at the beach load (35-40 s in `c1-watch-a`), the list is a new allocation whose copy we have not recorded, and the game walks old memory. 3 of 6 beach loads with cold pipelines in the cycle 1 test phase and 1 of 2 all-on retime runs; about 1 in 10 warm | disassembly, `c1-watch-a`, `c1-watch-b`, 2026-12-10 |
| Cold pipelines per switch set | a new codegen switch combination compiles about 160 compute pipelines cold (the 6-7 MB modules about 50 s each); recode draws use a heap set, which upstream's pipeline-library fast link refuses, so every new draw pipeline is a full driver compile; the warm compiles persist in the driver's own cache, not in the app's pipeline file | `c1-all-i`, `c1-watch-a` |
| 007 beach frame, revision 3 | 57 ms (174-175 frames per 10 s), GPU 33.7 % busy, about 1,900 operations (1,330 draws, 570 dispatches), 43 submissions | r1719-render, 2026-12-09 |
| 007 render thread at the beach | 89-91 % CPU. Per frame: fence waits 37.7 ms (mid-frame 19.4, frame pacing 18.3), game code 6.7 ms, our HLE 12 ms (`GuestCopyOut` 4.3, `sceAgcCreateInterpolantMapping` 2.9, write faults 1.5, other 3.5) | r1719-render, named sampler, 2,562 samples over 41 s |
| `GuestCopyOut` on the render thread | memory core mutex wait (`MemoryCoreHold`) 26 %, `WindowsMappings` lock in `BeginHostWrite` 30 %, `VirtualQuery` on every call 18 %, the rest small | r1719-render, same samples |
| Per-thread CPU at the beach | rc record 81-86 %, rc encoder 81-87 % (about 7 ms of work a frame, the rest spinning), rc lane 0 39-42 %, rc builder 0 and 1 35-43 %, rc commit 15-18 %, game submit thread 11-13 % | r1719-render threadcpu, r1716 `[recode-encoder]` |
| Stage counters at the beach | resolve 59-66 ms a frame (with waits), record 39.5-40.5 ms (21 us an operation), host copy about 35 ms (mostly readback waits) | r1719-render `[recode-stages]` |
| Frame timeline | game submits over 53 ms; lane reaches the flip 36.6 ms later; record 24.1 ms after the lane; release 1.8 ms after record; period 60.8 ms | r1714-tl-a |
| Submissions and gaps | 43 submissions a frame; gaps over 1 ms total 43 ms a frame (the game waiting inside its frame) | r1714-tl-a `[recode-frame-gaps]` |
| Faults at the beach | 796 write faults a frame, one protect call each, 31 on GPU-owned pages; handler 20.9 ms a frame (render thread 1.5, other game threads about 19; lock 1.2, protect 3.6, the rest unattributed, probably parks on GPU-owned pages) | r1719-render `[recode-frame]` |
| Consume at the beach | 3.9 ms a frame on the submit thread (hash 1.8, protect 1.3, walk 0.6); about 1,850 dirty pages (7 MiB) a frame, mostly in the 2 MiB rings at `0x424a..` to `0x424c..`, `0x3515600000`, `0x3a6c800000`, `0x3a6cc00000`, `0x3000000000` | r1718-dr-a |
| Record profile | draws 20.5 %, dispatches 12 %, consume 12 %, known buffers 12 %, deferred images 7.1 %, table images 4.5 %, shape hand-overs 4 %, change notes 2.9 %, uploads 2.7 %, surface drains 2.5 % (overlapping shares) | r1715 |
| Record on more threads | 65-70 % of record is ordered state work, 8-10 % pure work, 14-17 % Vulkan encode and submit; queue 0 is 85 % of record | Plan agent, 7 Dec; r1641 |
| Capture cost | miss 60-65 us, hit 3.7-3.8 us; about 1,050 misses a frame; 85 % of invalidations are per-frame pointer words; per draw decode 5.4, prepare 6.0, capture 34.1, materialize 1.4 us | r1661, r1665, r1677-base, r1682 |
| Repetition | 372 runs a frame between sync points, 1,893-1,920 operations, 98 % of operations replayable | r1653-sega |
| Record plan census | draws repeat about 86-90 % without target addresses in the key (25-35 % with them); dispatches 75 % fully, the rest image changes | r1697-r1699, `archive\notes\DESIGN-RECORD-TAPE.md` 0b |
| Stage tuning, 7-9 Dec | builder-driven commits 151-153 against 157-161 frames per 10 s (r1627, r1628); commit thread 158-162 against 164 (r1631); late-bound known buffers no gain (r1685); run consume 452 against 537-550 ms of consume per 10 s plus 317 ms of prologue, frames 169 against 168-176 (r1717); four builders crash at the beach load (r1543) | `archive\notes\core-review\04-findings-ledger.md` |
| W1 to W3 (consume on the lane, 64 KiB opens, streaming chunks) | No title faster; W1 made LEGO worse (r946); W3 cut LEGO faults 1,372 to 428 a frame and handling 11.6 to 3.9 ms at the same 62.6 ms; FF lost fires and characters with W3 in 2 of 3 runs (pages written later in a frame reached the mirror a frame late) | `archive\notes\PLAN.md`, r946-r952 |
| P1 GPU fetch of known buffers | inline mirror anchor fast on the GPU (`46bc8ad89620` 1.3 against 4.2 ms) but the picture went black within 15 s: the mirror held the per-frame ring bytes of the frame's first submission only (busy pages are hashed once a frame) | r1673-r1677, `archive\notes\DESIGN-REPLAY.md` |
| Hashing busy pages at every consume | record 72-85 ms against about 42; picture right | r1684 |
| Replay cost estimates | lane 2-2.5 us an operation (decode 1-1.5, key 0.2, patch 0.3, item 0.3); record about 1 us an operation plus about 10 us a run; full replay about 21 ms a frame, GPU bound | `archive\notes\DESIGN-REPLAY.md` (estimates) |
| Record plan cost estimates | full hit 2-3 us, partial 6-9 us, miss about 24 us; run prologue and epilogue 3-6 us | `archive\notes\DESIGN-RECORD-TAPE.md` section 4 (estimates) |
| Old SRT tape path at 007 | 99.998 % of `EvaluateRuntimeSourcesImpl` calls left before `SrtTape::Run`; SRT evaluation 41.3 us a capture (78 % of capture) | r1432b, r1431-profile |
| GPU at the beach | dispatch timestamp ranges sum to about 25 ms a frame (3.95 s per 10 s) against 19 ms of GPU busy; `46bc8ad89620` 4.2 ms (3.6-3.7 fused), `845afc0d3193` 1.7 ms, `898de76ccde7` 1.6 ms, `2b3b07bbf38a` 1.5 ms, `2fd1532cf702` 1.3 ms; detile 0.49 s per 10 s (about 3 ms a frame) | r1653-gpup, r1656-gpup |
| Fused multiply-add and the loading crash | 007 loading crash (RenderThread `+0x17bd927`) in 5 of 14 beach runs with fused multiply-add, 0 of 8 without; about 1 run in 10 without it | r1686, r1543 |
| Stage cost per draw on Kyty, GTA5 Performance (1,330 draws) | about 4 us on each of four stage threads, 5.3 ms a frame each | machine A, 2026-11-17 |
| Host import against device reads (NVIDIA, Windows) | 164 against 45 ms of draws a frame | upstream's note |
| Mirror against GPU page table | +6 % against +28 % GPU; host memory +57 % | AnyKyty, issue 168 |
| C1a: sparse mirror and the mapped type | not available (`memoryTypeBits` 0x2); CPU read of the mirror by GPU copy 41 us for 4 KiB, 59 us for 1 MiB | `MirrorMachineCheck`, 2026-11-21 |
| C4b: releasing completions after landings | LEGO 54.6 against 52.8 ms (+3.4 %) | r540, 2026-11-22 |
| C8: one mirror buffer | one sparse buffer over a window from 0 (960 GiB asked, 864 GiB granted) | 13cfa96c67 |
| Yōtei | 3,789 draws and 2,616 dispatches a frame; 10.9 GB private commit and 7.4 GB VRAM before its first scene on the route | issue 168; r559-yotei-c5 |
| Ray tracing, GTA5 Fidelity on Kyty | 41 fps emulated walks against 66 fps native ray queries | machine A, 2026-11-17 |
| Cycle 37 (`r1784`, `45f77ac971`): `unchangedOpen` + default-off indirect count guard + narrow indirect barriers | 3/3 beach clean (`on-a` 53.0/57.1, `on-b` 51.2/55.0, `on-sample` 52.7/58.0); GPU busy rose `61.2% -> 72.1%` (`on-b`), `record 35.13–35.94 ms`; `0x3f00000000` (`3,973 ms`) eliminated from `[recode-owned]` (`unchanged faults 169,186: 51 opened, 16 revoked`), next parked blocks `0x3f00080000` (`3,046 ms`) and `0x42c0ff0000` (`2,816 ms`); indirect GPU argument copies `74,421 -> 63,315` (`0` with count check, remaining `63,315` are `Rule::Constant` vertex/instance patches) | `rt-r1784-on-a`, `-on-b`, `-on-sample` |
| Cycle 38 (`r1785`, `bef78d7667`): lock-free `UnchangedOpenIn` skip in `FlushGpuWrites` + `RecordDrawArguments` fast path for `Rule::Constant` | 3/3 beach clean (`on-a` 52.2/56.0 `record 33.60 ms` GPU `71.8%`, `on-b` 52.9/58.9 `record 33.97 ms` GPU `68.1%`, `on-sample` 53.1/61.2 GPU `65.5%`); `flushes` -92% (`1.41M -> 115.5k`), `resolve` `112.77 -> 71.58 ms`, `fault handler` `42.58 -> 23.57 ms`, `rc builder` park `2,955 -> 1,588 ms` (`0x3f00080000` `1,669 ms`, `0x42c0ff0000` `1,421 ms`), `record` `33.60 ms` (`17.6 us/op` — new best!) | `rt-r1785-on-a`, `-on-b`, `-on-sample` |
| Cycle 39 (`r1786`, `92e8564a2d`): batched `RecordDrawArguments` barriers (`256`-op cap) + narrowed `ImageDetile` barriers | 3/3 beach clean on attempt 1/3 (`on-a` 51.5/57.7 GPU `68.0%`, `on-b` **50.1/55.3** peak `197` presents/10 s GPU `65.5%` `record 34.08 ms`, `on-sample` 51.6/55.6 `193/192/192` GPU `66.4%` `record 34.76 ms`) | `rt-r1786-on-a`, `-on-b`, `-on-sample` |
| Cycles 40–42 (`r1787`–`r1789`, `15b21be484` / `7f03127828` / `b71f611b9f`): `RecordLoop` deadline & `GpuOwnedOrUnchangedOpenQuiet` reverted; kept `mappedKnownCache` pre-`GpuWrittenIn` fast path | `r1787` (`3 ms`/`5 ms` label deadline) regressed (`on-a` 55.8/63.0, `on-sample` 3/3 `onBeach=False`); `r1788` (`GpuOwnedOrUnchangedOpenQuiet`) stalled 3/3 at 110 s; `r1789` (reverted both, kept `mappedKnownCache` fast path) 3/3 beach clean on attempt 1/3 (`on-a` 53.6/57.8 `record 34.43 ms`, `on-b` 52.9/57.3, `on-sample` 51.6/56.4) | `rt-r1787` to `rt-r1789` |
| Cycle 43 (`r1790`, `0731d68df3`): exclude read-only depth/stencil/HTILE from `passTargets` + narrow `start.barrier` | 3/3 beach clean on attempt 1/3 (`on-a` 52.2/56.2 GPU `65.1%`, `on-b` 52.6/57.2 GPU `63.6%`, `on-sample` 52.7/56.9 GPU `60.4%` [down from `65.3%`]); `PassFeedback` breaks `-95%` (`17,745 -> 894`), `forced` pass breaks `-94%` (`17,929 -> 1,069`), `passes begun` `-38%` (`41,054 -> 25,555`) | `rt-r1790-on-a`, `-on-b`, `-on-sample` |
| Cycle 44 (`r1791`, `7829b24750`): event-driven `ProgressWatcher` `HasCompletedInFlight()` reap + `250 us` `APS5_RECODE_LABEL_DEADLINE_US` | 3/3 beach clean on attempt 1/3 (`on-a` 50.8/55.7 [-1.4 ms] GPU `61.7%` `record 34.31 ms`, `on-b` 50.7/55.8 [-1.9 ms] GPU `62.5%` `record 35.15 ms`, `on-sample` 53.1/58.2 GPU `62.5%` `record 38.66 ms`); `rc record` asleep `-57%` (`1,173 -> 503 ms`), `guest label` waits `-38%` (`13.3k -> 8.2k`), `parked submit` waits `-43%` (`13.2k -> 7.5k`), `idle reaps` `-98%` (`64.3k -> 1.16k`) | `rt-r1791-on-a`, `-on-b`, `-on-sample` |
| Cycle 46 / Wave 1 (`r1794`, `162e1cee12`..`7038fd997e`): dead write-back elision, narrowed `ALL_COMMANDS_BIT` barriers, CPU-clamped indirect dispatch & narrow leading barrier, `GpuImages` 75% `used[]` gating, `CommandEncoder` 4 KiB batching + 500 ns spin, `Driver::completedMutex`, in-pass heap dedup, stage-filtered push constants, `resolvePage` staged check | 3/3 beach clean (`on-a` 50.6/56.8 `195/191/194` GPU `53.8%` `record 34.51 ms`, `on-b` **48.7/53.8** [-2.0 ms — **all-time best!** `200/203/202` presents, GPU `53.6%` = `26.1 ms/frame` vs `31.7 ms`, `record 32.34 ms`], `on-sample` 50.9/58.6 [-2.2 ms, `194/180/191`, `record 36.11 ms`]); `rc encoder` CPU `-54%` (`50% -> 23%`), `GPU-written records replaced without write-back` `9,406`, `GpuImages` readbacks `0` | `rt-r1794-on-a`, `-on-b`, `-on-sample` |
| Cycle 47 / Wave 2 (`r1796`, `c9e262fb01`, `2125af0296`): gate dead `SharedHandoff::Offer` + 12 KiB `SnapshotRing` copies on `!Loop::OwnsLoop()`, reuse pre-decoded `Pm4::DrawParameters`, lock-free `TouchCachedPipeline` + atomic LRU, `DrawPipelinePending` `lanePlan` cache, continued-pass target/event/memo coalescing, zero-alloc `copyTemplateWordsReuse`, no-`reads` `RecordPrecheck`, `ReadLists`/`LanePlans` `Ways 8->16`, `ReadLists` `Sets 2048->4096` + non-evicting refusals, `servedTableMap()` planning, `RecordLoop` fixed stage array | 3/3 beach clean (`on-a` 51.7/56.8 `192/188/192` GPU `54.5%` `record 36.71 ms`, `on-b` **47.9/52.8** [-0.8 ms vs `r1794`, -2.8 ms vs `r1791` — **new all-time best!** `210/206/206` presents, GPU `61.1%`, `record 32.18 ms`, `host copy 12.36 ms`, private `16,420 MiB`, VRAM `8,292 MiB`], `on-sample` 52.6/57.8 `188/181/174` GPU `60.7%`); `rc lane 0` CPU `44% -> 33–36%`, dead handoff offers `3.5M -> 0` | `rt-r1796-on-a`, `-on-b`, `-on-sample` |
| Cycle 48 / Wave 3 (`r1799`, `d562c7b5c8`..`40868014ca`): single-dispatch batched indirect draw patching (`DrawArgumentsBatch.comp`, `local_size_x = 64`), epoch-validated 512x4 `PrimState` cache (`sceAgcCreatePrimState` in `libSceAgc/Shader/src/PrimState.cpp`); reverted graphics-stage `GpuImages` default (`+5.4 ms/f` menu GPU regression + monolithic pipeline rebuilds) and deferred `uvec4` bindless probe SPIR-V edit until cold-pipeline GPL linking is enabled (`ShaderCacheVersion` `492bf1227c167f86` holds 953 warm beach pipelines) | 3/3 beach clean on attempt 1/3 (`on-a` **49.1/55.0** [-2.6 ms vs `r1796-on-a`, `200/201/200`, GPU `54.7%`, `record 33.72 ms`, private `16,261 MiB`], `on-b` **49.6/54.5** [`199/199/196`, GPU **`53.6%`** = `26.6 ms/f` vs `29.3 ms/f`, `record 33.13 ms`, `host copy 13.43 ms`, private **`16,153 MiB`** (-267 MiB), VRAM `8,260 MiB`], `on-sample` **52.2/57.8** [-0.4 ms, `189/190/190`, GPU `54.3%`, `record 35.30 ms`, private `16,560 MiB`]); `Shader.ResolveGraphicsStagesAbi` `214 ms/10 s -> 0.0 ms` on steady beach, `93,176` indirect draws batched cleanly | `rt-r1799-on-a`, `-on-b`, `-on-sample` |
| Cycle 49 / Wave 4 (`r1801`, `2f4ceb8fd6`, `caa20cc7a5`): Post-Wave-3 architectural rewrite across GPU bubbles/barriers (`APS5_RECODE_INDIRECT_GROUP_COUNTS` default-off killing 283/f drains, deduped dispatch conflict barriers, `GuestUse::writeOnly` relaxed `handOverForWriters`, dropped `HOST_BIT` from `flushDeferredDispatch`, non-draining `waitSemaphores`, pass-open label deferral `APS5_RECODE_PASS_LABEL_DEADLINE_US=2000`, narrowed `ResidencyService`/`ImageDetile` barriers), CPU `rc record` & encoder wake storm (lock-held 16-op `CommandEncoder::BeginBatch`/`EndBatch` burst + 20 us spin + 64 KiB auto-publish, `RecordQueue` `popWaiters` wake gate, in-place `MetadataClears` early serial, `GpuImages` `CheckUnsourced` replacing 16k sweep, batched `TableReaper` notify, pre-`skipEvents` depth retire, `Events::RecentCount` 262k->32k, `PassHazards` containment fast path), and `host copy`/`MemoryCore` (`coreWatchSpanEnd` `MEM_WRITE_WATCH` retention, Win32 `SRWLOCK` `CoreMutex`, 600-frame watch retention, `tryPromoteToWatch` on `Reclaim`, batched `protector.Apply`, lock-free `Take*` gates, zero-copy `InlineReadBack` + empty batch landing skip) | **NEW ALL-TIME RECORD!** 3/3 beach clean on attempt 1/3 (0 retries, 0 crashes, 0 stalls): `on-a` (`cold=1`) **46.1/49.4** (`219/215/215` = 21.7 fps, -3.0/-5.6 ms vs `r1799-on-a`, GPU `63.7%`, `record 25.79 ms` [-7.93 ms], `host copy 11.66 ms` [-3.28 ms], private `16,865 MiB`, VRAM `8,226 MiB`), `on-b` **45.9/49.0** (`203/216/215` = 21.8 fps, -3.7/-5.5 ms vs `r1799-on-b`, -2.0/-3.8 ms vs prior record `r1796`, GPU **`62.4%`** = `28.6 ms/f` active, `record 27.47 ms` [-5.66 ms], `host copy 10.41 ms` [-3.02 ms], private `16,797 MiB`, VRAM `8,991 MiB`), `on-sample` **46.8/49.8** (`213/175/211`, -5.4/-8.0 ms vs `r1799-on-sample`, GPU `57.0%`, `record 26.33 ms` [-8.97 ms], `host copy 10.41 ms`, private `16,578 MiB`, VRAM `8,301 MiB`); encoder wakes `-82%` (`436k -> 79.5k`), drains `-76%`, lock wait `-95%` (`8.4 -> 0.4 ms`), `PassBreak::NewBatch` `-25%` (`65 -> 49/f`), submits `~102 -> 78/f`, write faults `329 -> 262/f`, `VirtualProtect` `-25%`, 50,476 empty batch landings skipped, `0` BDA faults/`0` written ranges across 16,635 buffers. GPU is now #1 bottleneck (`~29 ms` active + `~10 ms` bubbles) -> Wave 5 targets GPL fix + `SpirvBackend` active GPU rewrite + uniform clear fast paths | `rt-r1801-on-a`, `-on-b`, `-on-sample` |
| Cycle 50 / Wave 5 (`r1803`, `43fdd14269`, `cb9fa60046`): 5A Heap GPL fix (`gapBits` sets 2 & 3 VUID-06614 fix in `Pipeline.cpp`, `APS5_RECODE_HEAP_PIPELINE_LIBRARY=1` default); 5B `SpirvBackend`/`Translation` active GPU rewrite (`fastMath` default ON with `APS5_SHADER_EXACT_FP=1` opt-out, `fusedFma` default ON with `APS5_RECODE_FUSED_FMA=0` opt-out, drop `DecorationNoContraction`, single-op `GLSLstd450Fma`/`NMin`/`NMax`/`Exp2`/`Log2`/`Sin`/`Cos`/`PackHalf2x16`/`UnpackHalf2x16`, trust HW FTZ in `f32DenormalFlushFor`/`floatUnaryValue`, branchless `DontInline` Mirror `bda_lookup`, skip dead `note_bda_write` atomics in Mirror mode with `APS5_RECODE_TRACK_BDA_WRITES=1` opt-in, `uvec4` bindless T#/S# & bucket loads); 5C `MetadataClears`/`HtileClears` shared-memory workgroup reduction (0 global atomics for uniform DCC clears), persistent 512-slot result ring buffers, recycled `PoolCache` descriptor pools, cached `DepthRecord` framebuffers, narrowed `ALL_COMMANDS_BIT`/`HOST_BIT` barriers, 1 s incremental pipeline cache flush (`UnsavedBuildNanoseconds`). (`r1802` forced `InlineMask` on `bda_lookup` causing 50 s `nvgpucomp` compiles; fixed in `cb9fa60046` with branchless `DontInline`.) | **NEW ALL-TIME RECORD!** 3/3 beach clean (`on-b`/`on-sample` attempt 1/3, 4K native `3840x2160`, 0 crashes / 0 device losses / 0 dropped draws): `on-a` **42.2/46.3** (`233/224/235` = 23.7 fps, **-3.9/-3.1 ms** vs `r1801-on-a`, GPU `54.5%` / `gpu_busy_ms/f 36.03 ms` [-6.04 ms vs `r1801`], `record 27.73 ms`, `host copy 10.94 ms`, private `16,329 MiB` [-536 MiB], VRAM `8,050 MiB`), `on-b` **43.1/47.9** (`228/225/230` = 23.2 fps, **-2.8/-1.1 ms** vs `r1801-on-b`, GPU **`54.5%`** = `23.5 ms/f` active [-5.1 ms vs `28.6 ms`], `gpu_busy_ms/f 36.10 ms` [-5.97 ms], `record 27.66 ms`, `host copy 10.66 ms`, private `16,678 MiB`, VRAM `8,358 MiB` [-633 MiB]), `on-sample` **42.8/47.7** (`230/229/228` = 23.4 fps, **-4.0/-2.1 ms** vs `r1801-on-sample`, GPU `48.7%`, `gpu_busy_ms/f 36.05 ms`, `record 28.14 ms`, `host copy 10.56 ms`, private `16,280 MiB`, VRAM `8,314 MiB`); `buffer_pool` allocs 1–3/10 s, 0 BDA faults on `on-a`/`on-sample`, `vk-pipelines` shrunk `332 -> 66.7 MiB` with GPL. Post-Wave-5 bottleneck is now balanced (`~23 ms` active GPU + `~13 ms` GPU bubbles/clears + `27.7 ms` `rc record` + `50 ms` `resolve`/`rc builder` GPU-owned parks + `43%` `sceKernelReadTsc` on `RenderThread`) -> Wave 6 targets CPU `rc record`/`resolve`/`RenderThread` + cold-compile fixes + remaining GPU bubbles | `rt-r1803-on-a`, `-on-b`, `-on-sample` |
| Cycle 51 / Wave 6 (`r1804`, `5cc3406dff`, `5b248aa019`): 6A batch/submit coalescing & `CommandEncoder` lock-paired burst (`RecordMutex` paired with `encoderBatch`, `ResetCompletedDescriptorPool` pool-locked), `RecordLoop` deadline/idle-settle tuning (`2500`/`5000`/`1500 us`), narrowed barriers; 6B `TableImages` cache/rebase reuse, `GpuImages` per-record depth `weak_ptr` (depth refreshes `4,889 -> 0`) + miss-ring swap, `OpenWhole` 64-page cap (`WholeLimitPages=64`), `WindowsMappings` `setCoreCap` / `protectCapped` fix; 6C `DrawRecorder` descriptor-pool reuse (`124 -> 50`) & indirect draw guard bypass (no `core/shader/recompiler` edits -> warm shader cache `507bae0cb3dece6f` kept) | 3/3 beach clean on attempt 1/3 (4K native `3840x2160`, 0 crashes / 0 device losses / 0 BDA faults): `on-a` (`cold=1`) **43.7/47.6** (`227/185/225`, GPU **`45.2%`** = `21.34 ms/f` [-2.34 ms vs `r1803`], **`record 24.27 ms`** [-3.46 ms], **`host copy 8.00 ms`** [-2.94 ms], **private `15,573 MiB`** [-756 MiB, **`<= 16 GiB` GOAL MET!**], **VRAM `7,646 MiB`** [-404 MiB]), `on-b` **44.8/48.9** (`176/218/138`, GPU `45.6%`, `record 26.95 ms`, `host copy 8.72 ms`, private `15,226 MiB` [-1,452 MiB], VRAM `7,599 MiB` [-759 MiB]), `on-sample` **42.0/47.1** (**new sample record! -0.8/-0.6 ms**, `227/226/193`, GPU `46.2%` = `21.60 ms/f`, `record 24.49–28.61 ms`, `host copy 7.97–9.54 ms`, private `15,752 MiB`, VRAM `7,655 MiB`). Massive subsystem wins (`submits -58.4%` `79 -> 32.5/f`, `TableImages` uploads `-78.6%` / held `-64%` / bound `-95.1%` / rebased `0`, `OpenWhole` unchanged pages `-80.2%` / protect time `-60.3%`, encoder sleeps `-63.4%` / drains `-52.2%`, draw record `12.8 -> 10.9 us`) were offset by **4 Wave 6 bugs**: (1) `DrawArguments*.comp` `limit == 0xffffffffu` guard bypass caused 6–9 multi-second `[recode-owned-wait]` GPU freezes (up to `2,511 ms`), (2) `2500/5000/1500 us` label/idle deadlines + skipped parked `honourSubmitRequest` delayed non-interrupt `RELEASE_MEM` labels (`RenderThread` `72.1%` spin-waiting in `sceKernelReadTsc()`) and doubled `rc builder` GPU-owned parks (`1,683 -> 4,268 ms/10 s`), (3) `GpuImages::ringNeedsSwap` missed `frame == ringFrame` guard (`ring drains 228 -> 793`, `batch` pass breaks `0 -> 37`), (4) `DrawRecorder.cpp` ungated `splitTimers` phase math. Deep profile shows ALL threads + GPU are 43–72% idle simultaneously from serial ping-pong latency + `21.3 ms/f` active GPU -> Wave 7 fixes all 4 bugs + attacks builder parks, `LanePlans` eviction/table replay, `host copy`, and active GPU time (`21.3 -> <= 14 ms/f`) | `rt-r1804-on-a`, `-on-b`, `-on-sample` |
| Cycle 52 / Wave 7 (`r1805`, `42b8e3b097`): Fixed all 4 `r1804` bugs (`DrawArguments*.comp` overflow guard restored, `GpuImages::ringNeedsSwap` frame check, `RecordLoop` unconditional `RequestSubmit` & `anyAwaitsOwn` recompute, `splitTimers` guard), decoupled synchronous `ReadbackAhead::BeforeRelease` (`APS5_RECODE_READBACK_AHEAD_SYNC`), `landDiffThrough` unchanged fast path, `ProgramBuilderPool` 4 workers / `pendingLimit` 16, non-blocking/coalescing `resolverLoop`, sub-page 64-byte `unchangedOpen` (`APS5_RECODE_SUBPAGE_UNCHANGED_OPEN`), `LanePlans` 32-way / `IdleFrames` 120 / live-variant preservation, `StartDrawPass`/`PassEndBarrier` dedup, dynamic rendering `LOAD_OP_CLEAR` for `startCleared` & `DepthRecord::Initialize` (`APS5_RECODE_LOAD_OP_CLEAR`), vectorized `DccClear`/`HtileScan`/`TextureDetile` `16x8` + unrolled `EQ0..EQ15` + narrow CMASK barriers (zero `core/shader/recompiler` edits -> warm shader cache kept) | 3/3 beach clean on attempt 1/3 (4K native `3840x2160`, 0 crashes / 0 device losses / **0 freezes** [`[recode-owned-wait]` `9 -> 0`]): `on-a` **44.4/48.2** (`222/224/214`, GPU `52.7%`, `resolve 44.82 ms`, `record 25.09 ms`, **`host copy 2.68 ms`** [`-66.5%`], private **`15,286 MiB`**, VRAM **`7,612 MiB`**), `on-b` **45.6/49.0** (`205/211/217`, GPU `52.9%`, `resolve 47.06 ms`, `record 25.85 ms`, **`host copy 2.69 ms`**, private `15,374 MiB`, VRAM `7,569 MiB`), `on-sample` **46.3/50.7** (`214/211/213`, GPU `52.9%`, **`resolve 41.48 ms`** [`-24%`], `record 26.98 ms`, **`host copy 2.71 ms`** [`-71.6%`], private `15,669 MiB`, VRAM **`7,373 MiB`** [all-time low!]). Proven wins: `GpuImages` `ring drains 793 -> 212` / `pass breaks 47 -> 2` (`batch 0`), `LOAD_OP_CLEAR` cut `passes begun 28,038 -> 25,132` (`command 17,108 -> 12,843`, `forced 2,783 -> 1,473`), `LanePlans` evicted `-64%` (`17.3k -> 6.1k`) / `failed check -> 64` / `RecordPlans` replay `39.1% -> 45.1%` / drops `-53%`. Three specific regressions cancelled the p50 gain: (1) `RecordLoop` `250 us` `parkedInterval` + immediate label `settleIdle` doubled submits `32.5 -> 70.6/f` (`NewBatch 5,021 -> 7,909`, GPU `+3.2 ms/f`), (2) decoupling `ReadbackAhead` without feeding its 41 learned blocks into `RecordInlineReadBack` gave `RenderThread` `5,936` extra GPU-owned faults (`5.0 -> 32.5/f`, write faults `261 -> 371/f`), (3) `landStaged()` returned before reaching `unchangedOpen` promotion (`only 7 opened` while 4 builders still parked `2.8 s/10 s`). | `rt-r1805-on-a`, `-on-b`, `-on-sample` |
| Cycle 53 / Wave 8 (`r1806`–`r1809`, `747078a0d9`..`ab2e37d72d`, shader edits reverted in `r1810`): Tested bundled `core/shader/recompiler` SPIR-V active-GPU rewrite (`DefineBindlessLookup` `DontUnroll` + flat probe, BDA vector stores, aligned buffer loads, fast-math `FPInterpolate`/`FPDot2`, atomic barrier drop, `shaderInt8`) + 3 `r1805` fixes (`RecordLoop` submit tuning, `ReadbackAhead` inline feed, `landStaged` `unchangedOpen`) | `r1809` showed `0 ms` active GPU improvement while causing `0x3b7` BDA fault + `VK_ERROR_DEVICE_LOST` and cold shader-cache rebuilds. All `core/shader/` edits were cleanly reverted back to `747078a0d9` in Wave 9 (`r1810`), preserving the warm `68.7 MiB` `507bae0cb3dece6f` disk cache. | `rt-r1806` to `rt-r1809` |
| Cycle 54 / Wave 9 Part 1 (`r1810`, `a9e05e626e`): Reverted Wave 8 `core/shader/` edits; `RecordLoop` shared idle/work ticks + `idleSubmitDelay` `2000 us` + deferred `seq_cst`; `ResidencyService` 8 MiB staging ring + surgical `GuestAllocationsChangesSince`; `ReadbackAhead` 16-bit `pageMask` + priority sorting + sticky blocks + `HotPages 512`/`MaxBatchHotPages 1024`; `DrawRecorder` `MapBudgetBytes 256 MiB`, LRU eviction, WC scratch, proactive `retireMapId`, `lineageLastId` rebase; `LanePlans`/`ReadLists` `Ways 128/64` + `AtomicStamps` + unlocked `writtenStorage`; `PageTable`/`MemoryCore`/`Intake` intra-frame busy promotion, `CapNone` protect skip, `DemoteIdleWatched 3600`, move-based `Intake::Submit`; `GpuImages`/`ShaderAddressResources` `RunAccessLimit 512`, exact `written` spans, `DeviceTable::OverlapsLive`, SSA `ShaderKnownBufferWriteOnlyMask` -> `GuestUse::writeOnly` | 3/3 beach clean on attempt 1/3 (4K native `3840x2160`, 0 crashes / 0 `DEVICE_LOST`): `on-a` (`cold=1`) **45.6/50.0** (`219/219/209`, GPU `50.6%`, `resolve 38.10 ms`, `record 27.57 ms`, `host copy 3.75 ms`, private `15,527 MiB`, VRAM `7,636 MiB`), `on-b` **45.0/48.5** (`222/224/210`, GPU `49.9%` / `gpu_busy_ms/f 35.665 ms`, `resolve 36.66 ms`, `record 29.23 ms`, `host copy 2.65 ms`, private `16,514 MiB`, VRAM `7,484 MiB`), `on-sample` **44.3/48.8** (`220/225/224`, GPU `53.7%`, `resolve 38.47 ms`, `record 26.12 ms`, `host copy 2.53 ms`, private `16,121 MiB`, VRAM `7,602 MiB`). Proven wins: `submits/f 50.4 -> 24.7` (`-51%`), `TableMaps uploads 17.7k -> 3.9k` (`-78%`), `whole` builds `722 -> 19` (`-97%`), `elements bound 433k -> 193k` (`-55%`), `host copy 2.53–2.65 ms`, `write faults 407 -> 344–376/f`. Deep profile revealed `RenderThread` is **80.8% idle spin-waiting** (`8.6 ms/f` real CPU = 115 fps capable!) and isolated 3 `r1810` regressions cancelling p50 (`LanePlans`/`ReadLists` `Ways 128/64` + moving `writtenStorage` doubled `read list` `2.66 -> 5.47 ms` & `replay` `8.60 -> 14.59 ms` [`+8.8 ms/f`]; `buffer_pool` jumped `31.5 MiB -> 1.83 GiB/10 s` & `deferred images 524 -> 899 ms`; `idleSubmitDelay 2000 us` raised `rc builder` parks `6.17 -> 9.55 ms/f`). Wave 10 (`r1811`) fixes all 3 regressions + ships Table-Aware `ReadLists`/`LanePlans`/`RecordPlans` + dword `UnchangedOpen` + `RecordEmit` & active-GPU cuts! | `rt-r1810-on-a`, `-on-b`, `-on-sample` |
