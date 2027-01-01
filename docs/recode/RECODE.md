# Unified GPU core (the recode): design, revision 6

For anyone who picks up the recode of AnyPS5's GPU driver without knowing earlier sessions. It says how the
core works now, which rules keep it correct, and what is built next. `CLAUDE.md` in the maintainer's work
folder holds the working instructions; this file is published in the repository as `docs/recode/RECODE.md`.
Both copies are the same text: change them together.

Shortened on 27 December 2026. Only what is true now is kept; build cycles 1 to 36, the beach measurements and
revisions 1 to 5 are in the maintainer's `archive/notes/`. Section 3.1 is complete and stays complete.

## 0. How to use this file

- Read section 3.1 for every file you are about to change. It lists what broke before and the rule against it.
- Section 6 is the current plan, section 7 what is not done and which ideas are closed.
- Work that cannot be recorded stops the game with `[recode-fatal]`. Every new quiet fallback gets a downgrade
  kind (`Unified/src/Downgrades.cpp`), every new switch a row in `docs/dev/ENVIRONMENT.md`.

### 0.1 The work cycle

1. Find the largest measured cost across the games (section 6).
2. Change it behind a switch, with unit tests (`tests/Unified*.cpp`), in small commits.
3. Build, unit tests, then the game it targets and one with a similar limit. Picture, device loss, fatal lines.
4. Time it: effects under 2 ms with the feature switched every 32 frames inside one run, larger ones with one
   run against the last accepted run.
5. Write the result here and in the maintainer's notes, pick the next cost.

### 0.2 Rules that shape the work (all from the user)

- **No old path.** Nothing on the route is served by the driver code of upstream or its caches, and there is no
  fallback to it. The core depends on nothing outside its own code.
- **The best end state wins regardless of effort.** Large redesigns are allowed, on the branch `experimental`,
  each behind an off switch. Stability comes first.
- **Native output resolution.** `APS5_OUTPUT_RESOLUTION` only by hand, never as a fix.
- **The default build is identical to upstream** (`ANYPS5_GPU_BACKEND` unset). Linux keeps compiling.
- **CPU and GPU features are detected at run time** and have a path for hardware without them.
- **The user decides** about upstream pull requests, a changed target, a second compute queue, and deleting data
  outside the work folder.

### 0.3 Words used in this file

| Word | Meaning |
|---|---|
| Guest | The PS5 title and its memory. Host: this PC and the emulator. |
| Operation | One decoded draw, dispatch, label store, wait, copy, fill or flip. |
| T#, S#, V# | The console's texture, sampler and buffer descriptors: a few words of guest memory. |
| Label, fence | A value the GPU stores into guest memory at a point in the stream; the title waits for it. |
| Mirror | One sparse device buffer whose offset equals the guest address: the GPU copy of guest buffers. |
| Lane | The thread of one guest queue that decodes and resolves its operations. |
| Builders, commit | Pool threads that capture and build programs for an operation, and the thread that hands them on in order. |
| Record thread (recorder) | The one thread that turns operations into Vulkan work for all queues, in guest order. |
| Plan | What replay reuses for an operation that repeats: programs, pipeline, layout, read list, record decisions. |
| Read list | A stage's compiled capture: which words to read, and which are addresses or key words. |
| Image record | The core's own image for a guest memory range and shape. |
| Batch, serial | One host submission of recorded work, and its number. |

## 1. Goal

Every title at a constant 60 fps (16.7 ms) or its own cap, with the right picture, at native resolution, on
machine A (RTX 5080 16 GB, Ryzen 7 9800X3D, 32 GB RAM, 3840x2160). CPU and GPU each have to fit into about 17 ms.
Upscaling and generated frames do not count.

Titles in work: 007 First Light, Age of Mythology: Retold, Astro Bot, GTA 5, Stray.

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
| Guest code may use 128 bytes below the stack pointer. | Windows pushes an exception frame onto the faulting thread's stack. | Titles are relinked with `--frame-red-zone` (record `.rzframe`, before 28 Dec the mark `APS5RZ01`); only then are page faults used. |
| 8 cores, 16 threads (Zen 2); titles pin their threads. | 8 cores, 16 threads (9800X3D), about twice as fast per thread. | About three busy emulator threads fit beside the title's own; no emulator thread spins when idle. |

Machine A: device-local host-visible memory exists but the sparse mirror cannot use it, so CPU reads of the mirror are GPU copies (about 41 us for 4 KiB).

### 2.2 The 007 opening cutscene (26 Dec, normal build `perf-later-2`, run `we-a1`)

The scene that decides since 22 Dec. Tools and raw data: `work\plan60\`, `work\storm\storm-39.*`.

| Shot (seconds of the run) | Frame ms | Recorder ms | GPU ms |
|---|---|---|---|
| 40-50 | 25.5 | 24.3 | 20.0 |
| 50-60 | 26.4 | 24.8 | 20.4 |
| 60-70 (cabin, the heaviest) | 36.4 | 33.4 | 23.2 |
| 70-80 | 28.8 | 27.7 | 21.7 |
| 80-90 | 24.3 | 23.6 | 20.5 |
| 90-100 | 25.9 | 23.4 | 22.1 |
| Whole scene | 28.2 (median 23.5, 99 % 40.2) | 26.5 | 21.5 |

Single frames of 280 to 320 ms occur at some cuts.

- **The game itself can do 60.** Menus and loading run locked at 16.68 ms. Its render thread has
  about 9 ms of real work a frame (the rest spins on a fence), all its threads together 42 to 47 ms.
- **The recorder alone sets the frame time.** It waits for input 1.0 ms a frame (cabin 1.4). Lane 0
  is about 700 operations ahead of it, its own work is 13.7 ms a frame.
- **Latency is not the limit.** The game starts frame N 5.5 to 7 ms after the release of flip N-2
  and hands the whole frame over within about 7 ms; the flip is released when it is recorded, not
  when the GPU is done. So the frame time is the time of the slowest stage, and a stage has about
  11 ms of lead to absorb a short spike.
- **The GPU is limited by how it is fed, not by the game's work.** One late frame frozen and
  replayed (`storm-39`), ms:

| Frozen frame | GPU ms |
|---|---|
| As recorded now | 16.4 |
| Independent compute may overlap (built; on by default since 26 Dec) | 14.3 |
| ... and our copies, fills and clears away | 10.5 |
| ... and our tiling conversions away | 9.2 |
| ... and one plain barrier where the game waits | 8.2 |
| Only the game's compute / only its passes | 3.7 / 2.8 |

- **Three quarters of the builders' time is one job.** They walk the shared texture tables again for
  every stage that uses them (54 of 71 ms a frame, 43 stages at 1.25 ms). Of about 12,800 entries, 32
  change per update, and the game hands the driver the list of the changed ones.
- **Images are saved for nobody.** About 30 times a frame the driver writes an image that another
  one replaced back into guest memory: 75 to 120 MiB a frame (`wh-l1`). Each save copies the range
  into a scratch buffer, converts the image over it and copies it back, with waits around each part.
- **Long single operations.** 2 to 5 ms of the recorder's frame are operations above 0.25 ms. About 30 %
  of that time is waiting for a memory-check lock another thread holds, 23 to 34 % are texture tables.
- **CPU of all threads, ms a frame.** It must stay near 130 at 60 fps (8 cores, 16.7 ms).

| Thread | Late shots | Cabin |
|---|---|---|
| Builders (8 together) | 71 | 100 |
| Game's render thread (mostly spinning) | 26 | 39 |
| Recorder | 24 | 34 |
| Game's job threads | 19 | 25 |
| Lane 0 | 16 | 24 |
| Encoder | 10.7 | 14.5 |
| Commit | 9.3 | 13.4 |
| `rc ahead` | 8 | 13.6 |
| Other lanes, host copy, unnamed | 15 | 20 |
| All | 183 to 223 | 293 |

- **The game lowers its render size** (1920x1080 down to 1472x828, then its own upscale to 4K) from the
  GPU time it measures. GPU time saved partly comes back as a sharper picture; the same control keeps
  the GPU near its target once our own share is small.

Corrected on 26 Dec: "60 fps on the heaviest frames is out of reach, the GPU is the hard limit" was
wrong (table above), and "the record thread cannot be split" was an estimate for splitting single
draws, not for splitting it into two stages.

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
  Rule: `runSharedThread` (`RecordLoop/SharedThread.cpp`) picks the lowest submission among queues that are not
  parked. Never prefer a queue to save a pass break.
  Guard: cabin recording (below).
- **I2. An earlier submission still being resolved holds back newer work, for a bounded time.**
  Cause: I1 alone sees only work that has reached a record queue; a lane can still be resolving an
  older submission. Rule: `RecordQueue::Expect` is called before a submission is pushed to a lane,
  and `EarlierWork` holds newer work for at most one millisecond (`EarlierWorkLimit`) in total for each
  awaited submission. A parked queue is never waited for. The limit is what prevents a deadlock, so
  do not make the hold unbounded.
  Guard: `testExpectedSubmissionsEndInOrder`, `testEarlierWorkIsHeldForABoundedTime`
  (`UnifiedRecordQueue.cpp`).
- **I3. Compute dispatches do not overlap on the GPU by default (user, 2026-12-24).**
  Symptom: device loss in 007 and Astro Bot. History: `5ba83f696f` (`r1855`) turned overlap off and
  widened the barrier at the start of a run; `ee7168550a` (20 Dec) turned it back on together with a
  stricter check for shader pointers no known range covers; it is off again since the shadow fixes
  of 24 Dec, as a safety measure. The separate `APS5_RECODE_COMPUTE_EPOCH_OVERLAP` was on in
  a run with a GPU time-out (`r1824`), but so was `PENDING_GHOSTS` for the first time, which timed out
  again on its own in `r1825`. It was rebuilt on 26 Dec with stricter rules (I28) and is on since then.
  Rule: `overlapsDispatches()` is true only for `APS5_RECODE_NO_DISPATCH_OVERLAP=0`. Turning it on
  by default is the user's decision and needs repeated long runs of 007 and Astro Bot without a
  device loss. A shader with an access that cannot be attributed takes the full barrier even then.
  Guard: the attribution cases in `BdaContracts.cpp`; long runs.

**GPU image table (`GpuImages/`)**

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
  `DrawRecorder/DepthRecords.cpp`) and skips it. Guard: cabin recording; there is no unit test, it needs a device.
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
  Rule: nothing takes memory out of the mirror because it was idle; only what lies under images that
  hold it is released (`ReleaseUnderImages`). Guard: none; beach run (`r1866`).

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
  newest check. A finished wait on a label raises the floor of its queue, to the moment itself if the game wrote the label (I123), to the floor of the
  work that stored it otherwise (I122); a new submission raises it only for itself (`NoteSubmissionEpoch`). Any new place where the game can hand data to work already
  submitted must raise the floor of the queue that waited (`Runner::handedFloor`), or draws read old bytes. Only code that records an operation
  may pass `BusyCheckFloor()` to a consume; everything else uses the current epoch. A builder that
  looks ahead (I65) counts as such code under one condition: it sets
  `MemoryCore::RecordingSubmission` to the operation's submission first. It may look past queued and parked
  label waits. A wait on a label the game wrote raises the floor before anything behind it is recorded, also
  when the order reaches another queue through GPU labels, so a check made too early no longer counts there;
  999 of 1,000 waits are on GPU labels, which hand over the floor of the work that stored them (I122). It looks past waits for the
  display too (I123). After a raised floor it looks again at queued work whose reads had busy
  pages. The record thread repeats every memory check, so a late or disabled helper changes nothing but
  time. Tests:
  `testBusyCheckServesEarlierFloors`, the submission cases in `UnifiedProtector.cpp`, and
  `testAheadTakesWorkInOrder`, `testAheadPassesLabelWaits` and
  `testKeptWorkIsLookedAtOncePerFloor` (`UnifiedRecordQueue.cpp`).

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
  passed the page before the game wrote it. A consume of given ranges announces those ranges under the
  consume lock and before it cleans anything, and reads the GPU-written sequence there too, so a GPU write
  recorded meanwhile is not overwritten by its upload (`NoteDirtyUnlessWrittenAfter`). Tests:
  `agc_unified_consume_publishes`, `testConsumeAnnouncesWhatItReturns` and the ranged case in
  `UnifiedProtector.cpp`.

- **I19. A page the table history covers is flushed before any word of it comes from guest memory.** The
  history (`TableUpdates`) serves a table page without waiting for the GPU's own copy, so the flush is
  skipped (`Page::unflushed`). Any other source needs it first, or the draw reads bytes from before the
  GPU's update: every new way to fill a `ShaderMemory` page calls `flushDeferred`, and a page whose words
  came from more than one history version keeps no `known` stamp, so it is compared word by word. Tests: `agc_unified_known_pages`.

- **I20. An image-table element that keeps the placeholder is woken by every event that could give it an
  image.** Tables pass from version to version without looking these elements up again
  (`TableImages::taken`), so a missed event leaves the image black for good. The events are: a record made
  at its address, a record there that gets its content (`SurfaceTable::Seed`), and a CPU write to its
  memory. A woken element gets the full lookup, and dropping the waiting list
  (`forgetWaitingElements`) makes every table look all of them up again. A record that can't serve the image wakes nobody (I130). A new way for a record to start
  backing an address calls `noteCreatedLocked`. A map written ahead (`Tables::Uploads`) is taken once and
  only while its device is attached. Tests: `testWaitersHearOfNewAndSeededRecords`, `testUploadsSurviveADetachWhileWriting`.

- **I21. Shaders read the first bytes of a known buffer without a range check, so the driver has to back
  them.** The recompiler gives every known buffer a `fixedBytes` (at most
  `KnownBuffer::FixedReadLimitBytes`, 4 KB): the end of the reads at fixed positions, which carry no check.
  Whoever fills in a known buffer's address for a draw or dispatch must keep bytes `[0, fixedBytes)`
  readable and zero past the buffer's end (`KnownReads`). A buffer shorter than that gets a copy with zeros
  behind it, a mapping of the full length when the GPU owns it, or the zero block; a buffer the shader
  writes never has fixed reads. A path that hands out a raw address without this check reads a neighbour's
  bytes or loses the device. The totals line
  counts short buffers, and `known-tail` notes the ones served without a copy. Tests:
  `agc_unified_known_reads`.

- **I22. A wave64 shader drops a lane exchange only on a proof, and an exchange never sits in a branch that
  lanes take differently.** On 32-lane hosts one group runs as two subgroups that meet at barriers. A
  barrier inside a branch only some lanes take hangs the GPU, so `SpannedBarrierInDivergentFlow` rejects
  such a module and the shader falls back to two lanes per invocation; that count has to stay 0 in a replay
  of the saved shaders. A region runs lane by lane (`LaneRegions`) only when `LaneProof` shows that a lane
  whose own mask bit is clear has no effect inside and ends with the same values, and a question it cannot
  answer counts as no. Workgroup-memory barriers follow the plan in `PlanWaveLdsBarriers`, where an
  access takes a barrier when any path into it leaves an earlier access unordered. `APS5_RECODE_NO_INDEPENDENT_LANE` turns
  the lane by lane regions off. Tests: `lane_proof`, `agc_driver_read_first_lane`,
  `agc_driver_spanned_ballot_sequence`, `agc_driver_lds_mask_waterfall`.

- **I23. A compute-queue dispatch decoded ahead of its waits is checked again when it is recorded.** Symptom
  before any rule: NaN lighting history at the beach, because a dispatch of queue 48 read a descriptor
  before the wait that ordered it had passed and took the storage of last frame's HDR colour. The first
  rule let a compute lane decode only after its last ordering wait was recorded; that kept each such lane
  waiting 26 to 29 ms a frame and the record thread waiting for the lanes. Rule now: the lane decodes at
  once and the dispatch carries a `Witness`, a copy of every range the decode read. The witness is taken
  between two decodes and the second one is used, so no write can fall between a read and its copy. The
  record thread checks it when the dispatch's turn comes. Changed bytes, a GPU write over a range, a range
  that was the GPU's or unreadable when it was decoded, or a dropped table that I12 followed all mean:
  decode again now. A builder does that while the queue is parked like for a pipeline build, because the
  record thread may have to submit the work the new decode waits for; never decode on the record thread.
  A program that needed it once waits for its turn from then on (`TurnKeepers`). Ranges of a followed
  table are not compared, since the reader's own version of them does not change (I12). That holds only
  once the earlier updates are in, so a submission whose wait for them ran into the 500 ms limit (seen
  while the graphics lane sat 30 s in first shader builds) is not decoded early.
  A decode step that reads guest memory must list the range in `decodeReads` or in the table ranges of
  its capture, or the check cannot see it. `[recode-early-compute]` counts dispatches decoded early and
  again, and names each program that keeps its turn. Tests:
  `agc_unified_early_resolve`, `testBlockingWait` in `UnifiedTableUpdates.cpp`.
- **I24. A check of the CPU-written pages may be skipped only without losing a write.** No picture fault
  stands behind this one; it holds the conditions under which two waits of the record thread were removed.
  (a) A wait that a value the GPU itself stored has answered raises the floor only to that of the work that stored it (I122): the
  processor signals its writes with a store of its own or by submitting the work that stores the label. `Labels::WaitSources` calls a value ours only when
  it equals the newest store in the label table and no earlier wait of the queue used that store. A store
  the processor was seen to overwrite counts as used, and an address the processor answered once is
  always checked.
  (b) Image copies and write-backs wait for a check on another thread only when it took a page they
  touch (`UploadsPendingBeside`), and must name every range they read or write.
  (c) A lane checks in slices and releases the locks in between (`ConsumeInSlices`,
  `ConsumeSlicePages`). The page table keeps the list of a walk, so a page no slice has
  reached is still dirty for every operation, and a whole check (`ConsumeNow`, the only kind the record
  thread may use) takes over what a walk has left. A walk is finished only when each of its pages was
  published by itself or by the check that took it over. Building the list again for every slice made
  loading 40 % slower (first attempt, dropped). A slice is 32 pages: in Astro Bot the lane of a compute queue held the locks 26 us at a
  time with 128, 120 times a frame, and the recorder ran into it. 32 pages: 0.53 ms a frame less (error 0.14, two in-run switches).
  (d) The hash of a busy page taken before the locks settles the page only when it equals the stored
  one: then the GPU copy holds what the page held after the check began. Any other result is hashed again
  under the locks. Requiring that nothing else had changed meanwhile threw nearly all early hashes away.
  Tests: `testWaitOnAFreshStoreNeedsNoCheck`, `testSlicesTakeEveryPageOnce`,
  `testWholeConsumeTakesOverAWalk`, `testSlicesHashEveryBusyPage`.

- **I25. A draw may skip the checks of the draw before it only while nothing stands between them.** No
  picture fault stands behind this one; it holds the conditions of the short draw path
  (`APS5_RECODE_DRAW_CHAIN`, `Unified/src/DrawChain.cpp`, `recordChained`).
  (a) Draws of one submission in one open pass, with no wait, store, copy, dispatch, metadata pass or
  writing draw between them, read memory the guest finished writing before it submitted. Memory the first
  of them checked needs no second check; a range no draw of the pass checked is checked in full first
  (render targets of the pass, waiting write-backs, image and depth records, processor writes, uploads,
  queued stores). Every other kind of operation raises `BreakDrawChain`.
  (b) What was checked is dropped as soon as the recorder, pass, batch, submission, queue, pass targets,
  guest allocations, residency, or the image or depth records change (`ChainScope`). A retired image
  record can leave a write-back over checked memory, so retirements count too.
  (c) Images are not looked at again, so the draws must ask for the same tables, requests and slots
  (`SameShape`), and no image or depth record may have been made or retired since.
  (d) Any doubt sends the draw down the normal path before a command is written. After the first command
  a failure drops the draw and reports it.
  (e) The first draw opens a chain only if it noted no written memory itself after it checked its images,
  and a chained draw that takes over newly written memory is the last of its chain (`chainQuiet`,
  `Refusal::Noted`): an image record made before that note has not seen it.
  (f) (Gone with the stream memory path, which was never switched on.)
  (g) `APS5_RECODE_DRAW_CHAIN=compare` must report next to no difference after any change to either path
  (at most 0.1 % of compared draws). Passes the normal path ended for an upload or an image refresh that
  arrived after the first draw belong to a later submission; they are listed as memory written later.
  (h) Up to 64 setups of the open pass are kept at once (`APS5_RECODE_DRAW_CHAIN_HELD`), because games
  alternate between materials. What (a) to (f) ask for holds against the first draw of the setup that is
  taken up again. Everything that ended the one chain ends them all: a pass change, a raised break, a
  refusal, also in a try that then failed. Written memory that was noted closes those that use it (y). The target
  state of a kept setup is compared again whenever another setup recorded in between.
  (i) A draw that writes buffers may open a chain, and draws may follow it, only if every write is a known range
  (no store through an unknown address, no storage image), no image or depth record lies over it, and each following
  draw writes exactly ranges the first one wrote and registered in the same batch. Any other writing draw raises
  `BreakDrawChain`, as in (a). While the pass holds writes, what was checked is dropped at every new step (I47), so
  that the pass sees every read of that step.
  (j) A held setup is found by one number (`ShapeOf`, taken when the draw's pipeline is found, after its slots are final).
  Every field `SameShape` compares before the pipeline has to be part of it; pipeline and pass state are still compared.
  A field left out binds another draw's images. The compare mode checks each hit against `SameShape`.
  (k) A known buffer that cannot be copied because the GPU wrote its page is read from its GPU copy (`mapChainKnown`), after
  the processor's writes to it were taken over under the conditions of the normal path; if that queues an upload, the draw
  goes down the normal path.
  (l) The first draw of a setup may open it itself (`openDirect`), but only inside a pass
  that is open and known (another setup holds it, or (ee)), and only if nothing has to be made or changed for it: same targets and pass state (`SamePass`),
  its written targets already belong to the pass, no write outside them, no storage image, table or bindless image, and
  pipeline, descriptor sets and every sampled image ready. An image is ready if its record is current, has no clear
  waiting, is in its sampling layout and no newer guest write lies over it. Reads of its images are checked against the
  pass targets, uploads, queued stores and the pass's writes like every other read, and its pipeline and owners are
  kept for the batch, because no draw before it did that. Anything else goes down the normal path.
  (m) Within one `ChainScope` a copy of a known buffer serves every later draw that asks for the same bytes, and a page
  that was once found readable and free of GPU writes is copied from without asking again (`CopiedRanges`): (a) says the
  guest finished that memory before it submitted. Neither holds while the pass holds writes or the setup writes buffers.
  (n) A draw whose shader reads memory that cannot be named (`shaderUnattributedBdaAccess`) may read anything, so on the
  short path nothing at all may wait: no queued store, no unsettled publish, no pending upload, and no replaced image
  with bytes to write back (for image descriptors read by address: none under the GPU's image table). Every such draw asks
  again (`verifyUnnamed`); one with a store that cannot be named never chains.
  (o) An indirect draw on the short path takes its arguments either from the copy made before the pass or from guest memory
  by the same function as the normal path (`argumentsReadable`, `snapshotArguments`).
  Arguments the GPU wrote or still writes, and counts read from memory, go down the normal path.
  (p) The builder lists the pages a draw reads once (`CollectReadPages`): the pages of its
  decode reads and, apart from them, the pages of its other reads. Together they hold every page of `uses` and `decodeReads`
  outside targets, writes and images, so the short path asks about the same memory as before (63 reads a draw become 10
  asks in Astro Bot). Whoever adds a kind of read to a draw after it is built has to add it to the lists.
  The list is made where the draw is finished. Until I118 that was `rc commit` for many draws, one thread for all of them. A read
  is therefore joined to the pages already listed before anything is sorted; sorting every read cost Age of Mythology 2.8 ms
  of that thread a frame and starved the recorder. Work added to `finishReplayed` is still paid by that one thread.
  (q) The thread that finishes a draw lists up to 62 cache lines the recorder will read for it (`Touches::Collect`), and the
  recorder prefetches them two draws ahead, the draw object four ahead. A list only holds
  addresses for prefetching; nothing is read through it, so a stale address is harmless. Only the thread that pops a queue may
  ask for `Upcoming`: the named draws stay in the queue until that thread takes them. In-run switch in Astro Bot: 1.95 ms a frame less (error 0.12).
  Tests: `agc_unified_draw_chain_tests`.
  (r) "Is an upload pending over my memory?" is answered without a lock when the answer is no (`PendingFilter`, one bit per
  16 KiB). Another thread holds that lock while it copies pages, and the recorder stood still behind it
  2.8 % of its time. The bits of a range are set as soon as the upload lock is held, before anything is copied, and are only cleared
  when no upload waits (I149); a set bit asks under the lock as before. Whoever adds a way to queue an upload has to add it to
  the filter first. In-run switch in Astro Bot: 0.40 ms a frame less (error 0.09).
  (s) The first draw with an image table opens its setup on the short path as well (`directTables`). The
  table is bound first, by the same code as on the normal path. The normal path still records the draw if that ended the pass, made or
  retired an image, left tiling work, or if an image waits to leave the layout of a target. A table with written images never takes it.
  The bound map is kept for the batch, and a new descriptor set is written only into a set nobody uses yet.
  A table can hold the depth image that is being drawn to. `directDepthFits` asks what layout the draw needs, as the normal path does;
  the first build did not, and the self-check found it in Age of Mythology (45 of 38,262 draws).
  (t) Tessellated draws take the short path too (`PlainStages`), except with a geometry stage or while
  their output is captured. Each draw brings its own lowest and highest level (`placeTessellationLevels`); two draws of one setup may
  differ in them. Control points and partitioning are part of the pipeline, which a setup shares anyway.
  (u) A draw that the short path has no form for leaves the setups of the pass open (`LeavesSetups`):
  one whose pipeline is not the one prepared ahead, whose images are resolved on the GPU, or whose stages do not fit. It is a draw like
  any other: it noted no written memory (e) and wrote only its targets, and whatever else it may have changed (pass, batch, records,
  clears, breaks) is compared before a setup is taken up again. All other refusals still close every setup. Before that each such draw
  sent the next one down the normal path as well.
  After any draw on the normal path nothing of a setup counts as bound (`Record`). Without that rule a setup kept over a writing draw (i)
  could draw with the vertex buffers and constants of that draw; Astro Bot had about 20 such places a second, no picture fault is tied to it.
  (v) Direct draws with a mesh shader take the short path and join packs (`MeshFits`). The shader reads its
  indices as a buffer, so no index buffer is bound and the index range is asked for like any other read. Count, first vertex, first
  instance and index size stand in the last 24 bytes of the first push slot (`placeMeshWords`, one function for both paths), and the
  number of groups comes from each draw (`meshGridOf`). Indirect draws need resolved arguments and strips that restart need a table made
  for the draw: both stay on the normal path.
  (w) A setup that writes buffers may open on the short path (`isRegisteredWrite`) if a draw of the same pass
  registered exactly the same ranges under (i) and since then no allocation, image or depth record changed. The list is emptied whenever
  the setups are dropped.
  (x) Reads of memory under an image record are fine on the short path if the record holds nothing that memory lacks (`readsUnsaved`): no colour record newer than memory, no drawn depth plane, no waiting clear. The first test looked only
  whether any depth record lies there, and the normal path then found nothing to save.
  (y) Memory noted by this thread (e) closes only the setups whose images lie in it, and those with image tables (`closeNotedSetups`). The thread remembers its last 1,024 notes for it
  (`Events::ThreadNotesSince`, sorted, touching ones joined). If there were more, all setups and the pass itself (ee) are dropped. A note over
  a target of the pass counts like any other: it comes from a target the draw prepared for itself, and
  a setup that samples a target the pass writes does not exist. Until 28 Dec it dropped everything, which sent about 1,000 draws a second in
  Astro Bot down the normal path. A draw notes its own targets as written when it is done; that is not meant here, so what to close is decided
  before its commands are written.
  (z) If no builder has found a draw's pipeline yet, the recorder looks it up itself before it tries the short path. It does so under its own lock, which `Detach` holds as well, and without `aheadMutex`: waiting for
  that one cost 0.7 ms a frame. Where both locks are taken, `aheadMutex` comes first.
  (aa) The self-check has to run in the scene it is meant for. `compare:N` works every N-th draw out both ways and draws the others on the
  short path. Until 27 Dec all draws of a checked run took the normal path; Astro Bot's replay fell behind on the map, and its checks never
  saw the flight. `scripts/checkread.py` (outside the repository) says whether a run reached its scene.
  One comparison reads constants back from graphics memory and takes about 0.9 ms, so N has to be large (499).
  (bb) Vertex and index ranges of up to 64 KiB whose pages the processor changed are copied for the draw, on the short path as on the
  normal one, and once for a whole pack (`copiesChangedInput`). They are asked for in order only, since
  the mirror does not serve them. Pages the GPU owns, wrote or still writes are never copied. Stray sent 390 draws a frame down the
  normal path for this.
  (cc) A draw may sample the depth image it tests against if it does not write it and the image is in its read-only layout
  (`directUses`, `directDepthFits`): only targets that the pass writes count as feedback. A depth plane whose memory is newer holds
  nothing that a read could miss (`UnsavedIn`, I55).
  (dd) The path asks about memory page by page. When a page lies partly under an unsaved image, the draw's own reads decide, as on the
  normal path (`readsBesideUnsaved`). Such a page is never marked as asked, or the next draw could read the image's bytes unseen.
  (ee) A setup can open in a pass that holds no other (`passBase`, `standOnBase`). The normal path leaves the
  state of the pass there (targets, pass key, record memo) unless (y) had to drop everything. Nothing that was checked is taken over
  from it: the first setup asks about every read and every image like (l). It holds for this pass, batch and target memo only, also after a
  raised break, and is dropped with them.
  (ff) A block of draws (I62) opens the setup of a draw that has none and goes on (`openInRun`). If the
  setup cannot be opened, the block ends before that draw, and the draw goes straight to the normal path: the reason is kept
  (`runMissed`, `runMiss`), asking twice would give the same answer.
  (gg) A depth array or a single layer of an image is found again by record, layers and view (`rememberArray`, `directArray`), under the same conditions as a plain image: record current, no clear waiting, sampling layout, no newer write.
  Test: `agc_unified_residency_tests`.

- **I26. A merged build of a shader replaces the first one only as a whole, and neither is freed while the
  other is in use.** No picture fault stands behind this one; it holds the conditions of the helper merges
  (`APS5_RECODE_HELPER_MERGES`, `Unified/src/HelperMerges.cpp`, `mergeHelpersOf`).
  (a) The only change to a module is that all its functions lose the `DontInline` flag. Descriptors, layout,
  specialization, push constants and subgroup size stay those of the first build, so either pipeline may be
  bound at any dispatch. Merging is on by default only for NVIDIA 617 and newer: drivers 591.86 to 610.74 hung
  on raw reads merged into their caller (`8c04efcfbc`), and 617.42 needs I27 and I36.
  (b) The merged pipeline is published once, by one atomic store after it is complete, and both live as long
  as the object that holds them. A dispatch reads the handle once and binds what it read.
  (c) The merged binary has its own file (`-merged<revision>.bin`), so a run with the switch off never loads it.
  (d) A large module is never built merged while a dispatch waits for it, unless the merged binary is
  already on disk: the driver needs up to a minute for the largest. If a merged build fails, the plain
  one is used.
  (e) Background builds run at the lowest priority, stop before the device goes away (`Queue::Drop`) and are
  skipped while memory is short.
  Tests: `agc_unified_helper_merges_tests`.

- **I27. The address of a raw memory read is never the result of a 64-bit choice.** Symptom: the device is lost
  at an address equal to a buffer's address with its upper 32 bits missing (buffer `0x47f15a0a30`, fault page
  `0xf15a1000`). Cause: a bounded raw read chose between `base + offset` and `base` with 64-bit `OpSelect`s, and
  NVIDIA's compiler (617.42) loses the upper half of such a choice in some shaders, always once the helper
  functions of the shader are merged (I26). Fix: the 32-bit offset is chosen (`offset` or 0) and added to the base
  once (`EmitStraightBdaRead`, `SpirvBdaRead.cpp`); the misaligned tail word does the same. A new raw read keeps
  to that form.
  Tests: `agc_shader_memory` (`CountSelectedAddressLoads`, the raw vector loads compiled both ways).

- **I28. Dispatches run side by side only inside one barrier group of the game, and an argument check made ahead
  holds only for its own run.** No picture fault stands behind this one; it holds the conditions of
  `APS5_RECODE_COMPUTE_EPOCH_OVERLAP` (on by default since 26 Dec by the user's decision, `0` turns it off).
  Evidence: two 330 s runs of 007 without a device loss, one of Astro Bot's title screen only. The earlier suspicion (I3) fell
  into the time of other, intermittent races that are fixed since; it was never shown to be the cause. If a device is lost again, turn this off
  first and see whether the loss stays.
  (a) The decoder numbers barrier epochs per queue (`Operation::barrierEpoch`, `leavesDispatchesUnordered`).
  Every packet that is not known to be harmless starts a new epoch, and so does every submission, label, wait,
  copy and flip. A new packet goes on the harmless list only if it changes registers and nothing else.
  (b) A run takes only dispatches of one queue and one epoch (`Recorder::joinsRun`). Buffers are not compared
  within it, because the game left them unordered itself. Images, indirect arguments and layout changes keep
  their waits.
  (c) A dispatch stays apart if its reads or writes cannot be attributed, if its resources are incomplete, or
  if it uses GDS or workgroup memory (`sharesRun`).
  (d) Any other command ends the run with the full barrier first (`Recorder::Commands`). Nothing may write to
  the open command buffer past it while a run is open.
  (e) When a run starts, the group counts of the indirect dispatches that follow in the same epoch are checked
  with it (`checkArgumentsAhead`). A dispatch uses such a check only if it joins that same run, in the same
  batch, with its arguments still at the same place in the mirror (`ArgumentChecks`); otherwise it is checked
  again where it stands. No indirect dispatch loses its check.
  (f) The look at the queue never waits for its lock, because the recorder's lock is held.
  Tests: `testBarrierEpochsSplitDispatches` (`UnifiedDecoder.cpp`), `testArgumentChecksEndWithTheirRun`
  (`UnifiedRecordQueue.cpp`), `dataRunAccessTests` (`Recorder.cpp`), `agc_driver_recode_indirect_arguments`.
- **I29. A save is not given up because another program holds one of its files for a moment.**
  Symptom: "SAVE FAILED - Failed to save the game" in 007, in 2 of about 1,080 saves (`vr-p1`, `vt-b1`); the
  save on disk stayed intact. Likely cause (the failing step was not logged then; the test reproduces the same
  error code): Windows refuses to rename a folder while anything inside it is open, as a virus scanner does with
  files just written, and the publish step stopped at the first refusal.
  Rule: in `libSceSaveData.native/Export.cpp` every rename, flush and lock of a save goes through
  `retry_while_held` (Windows only, about half a second at most), and a failed publish, recovery or prepare
  names its step in the log. Only "access denied" and "in use" are tried again.
  Guard: `guest_savedata_backup_recovery_held_save`.
- **I30. One wait for every memory check covers a submission, never more.** No picture fault stands behind
  this one; it holds the conditions under which repeated waits of the record thread were removed.
  A draw or dispatch whose addresses are unknown, or that reads the GPU image table, waits for every memory
  check in flight, because a check on another thread may have marked a page clean without having queued it.
  The check of a submission ends before any of its operations is recorded (`ConsumeTickets`), so after one
  such wait everything the game wrote before that submission is queued. Later operations of the same
  submission may skip the wait (`ConsumePublishes::Covered`) under these conditions:
  (a) The key is the submission and the busy floor (`recordingCover`). Another submission waits for itself, and
  so does the same one after a wait that guest memory answered, since that wait raises the floor (I16).
  (b) The key is read before the wait, so a floor raised during it is not covered.
  (c) An operation that skips it still waits for checks that took a page of its own known ranges
  (`AwaitPublishesOver`): the thread that looks ahead checks such pages at any time.
  (d) An operation recorded outside a submission always waits, and uploads without named ranges do too.
  Tests: `testOneWaitCoversASubmission`, `testCoveredOperationsSeeTheirSubmission`.
- **I31. "Is this memory mapped twice?" never waits for the game's own mapping calls, and is never answered from
  half a change.** No picture fault stands behind it; it is the rule of the lock-free alias answer
  (`DirectMemoryAliased`, `libkernel/DirectMemory`). The recorder asks it for vertex and index inputs and used to
  wait on the lock that a map or unmap call holds for its whole length, about 5 % of its time while the game streams.
  An answer is reused only while `g_directMappingsGeneration` is unchanged, and every change of the mapping tables
  goes through `InsertMapping` or `RemoveMapping`, which raise it under the exclusive view lock. A range that a
  running remap covers, by address or by physical memory (`DirectMapChangeScope`), still waits for the map lock:
  between the removal and the new entry it would look unmapped, and an aliased buffer would be imported once and
  read stale. Guard: `guest_memory` (`CheckAliasQueriesFollowTheMapWithoutItsLock`).
- **I32. A page first written after a submission is not read again for that submission.** No picture fault stands
  behind it; it is I16 for pages that are written once in a while instead of all the time. The write fault that
  opens a clean page notes the epoch (`firstWriteEpoch`). If that is not older than the floor of an operation,
  everything the operation may read was in the mirror before the write, so the check leaves the page alone and the
  next submission takes it. A finished wait on a label of the game raises the floor and ends this at once. It holds
  only under these conditions:
  (a) The upload that made the page clean is known to be done. The stored page hash says so, because it is stored
  after the upload was queued; without one the note is 0 and the page is checked.
  (b) The writer is the game. A driver thread that records an operation leaves no note, and every write the driver
  makes for the game goes through `InvalidateBusyCheckedIn`, which notes its epoch for each 64 pages
  (`hostWriteEpoch`). Submissions up to that epoch check those pages, since a later operation of the same
  submission may need the driver's write. A new path that writes guest memory has to call it too.
  (c) The GPU never wrote the page (`gpuWritten`), else guest and mirror have to be merged.
  (d) The reader passes the floor of its own submission; a check with floor 0 takes every write. Tests: `testLaterWritesNeedNoCheck` (`UnifiedPageTable.cpp`) and
  `testWritesAfterASubmissionWaitForTheNext` (`UnifiedProtector.cpp`).
- **I33. A replaced image pays its memory back block by block, and each byte once.** No picture fault stands behind
  it; it keeps partial write-backs exact. When another image takes over the memory of an image (a "pending ghost"),
  the bytes not yet in the GPU mirror are listed in `live`. A reader, a writer or a new image takes only the 64 KiB
  blocks it touches out of that list (`TakeAskedBlocks`); the rest stays owed. It holds only under these conditions:
  (a) Every byte of `live` leaves the list exactly once: written back, or overwritten by something newer. Newer
  writes come from the change log, newer images and depth records; all three are looked at before each partial
  write-back (`trimPendingGhost`), not only at the last one.
  (b) After a partial write-back the change log is read from the serial noted one look earlier (`checked`), not from
  the image's own stamp, so the note of our own write-back cannot make the log look overrun and drop the rest.
  (c) The write-back goes straight into the mirror (`WriteBackRanges`, `SplitWriteBack`) only for thin images with
  storage support and cuts between elements. An element cut by a range goes through the copy, because writing it
  whole would overwrite newer bytes beside it.
  (d) The rectangle of a part must hold every element whose bytes lie in the range. For tail levels and PS4 tilings
  it is the whole level, and the byte window in the shader does the cutting. Tests:
  `agc_unified_write_back_parts`, `agc_driver_recode_image_round_trip` (random spans against the whole write-back).
- **I34. A version stamp covers exactly the bytes the kept words were read from.** No picture fault stands behind this one; it is the
  rule that lets an unchanged image table be used without reading it. A stamp over a wider range never matches for tables the GPU
  scatters into (their stamp is a sum over the blocks of the range), a narrower one would miss writes. `ResourceMaterializer.cpp`
  stores a stamp only when its range holds the whole range read (`KeepStamp`). Builders meeting the same new version wait at most
  2 ms for the one building it, and only with a valid stamp, when no GPU write is pending on the table. Guard:
  `verifyOffsetTableStamp` (`agc_shader_table_snapshot_reuse`).
- **I35. In a patched image table every key with the same value shares one record, and patch and full resolve build an entry with the
  same function.** Fault (found by test, 26 Dec, not seen on screen for certain): a changed key whose value another key already had got a
  second record. When that value changed later, only the first record followed, so the second key kept naming an old image (a wrong
  texture for as long as the table was patched). Two more in the same code: the sampler fault words were a quarter of what the shader
  indexes, so a table sampler could read the image slots as its fault; and packed storage images were converted by a shorter list of
  formats than in a full resolve. Now `TableDiff` names the key that already has the value, `TablePatcher` counts the uses of records and
  elements and takes freed ones again (`ResolvedImageTables::freeRecords`; the map no longer grows), and `tableElementWords` is shared.
  Guard: `verifyImageTablePatches` (`agc_shader_table_patches`), 3,000 random updates against a full resolve.

- **I36. A merged build is used only if its compiled code writes every register spill before reading it.** Symptom
  (Astro Bot, 26 Dec): the device is lost at an address without its upper 32 bits (`0xa0a1a000`, `0xa221b000`,
  `0x971b4000`), in dispatches `5b0cd1decbcb5219` and `c3c32b662983c015`, after 70 s to 390 s of the first cutscene, never
  with `APS5_RECODE_HELPER_MERGES=0`. Cause, read from the compiled code: in very large merged shaders NVIDIA's
  compiler (617.42) keeps registers in the workgroup's shared or local memory, and where only the lower half of an
  address changes (`address & ~3`) it reads the slot of the upper half before anything has written it. The value is
  what an earlier job left there, often the right one, so a long run without a loss proves nothing. No SPIR-V form
  avoids it: choosing the two halves apart (`e87780350e`, taken back) moved the fault to another shader.
  Fix: `SpillCheck` (`Unified/src/SpillCheck.cpp`) walks the compiled code of every merged build, fresh or from
  disk, over all branches. A slot read on any path before a store refuses the build, and the plain one stays; so
  does code it cannot follow (calls, indirect jumps, an unknown format). Refusals are in the log
  (`helper merge refused`) and in the census line (`refused`). 26 Dec: 5 of 669 merged shaders of five games, all
  Astro Bot's, both shaders that crashed among them; none in 007.
  Some plain builds read a slot early too, but they have calls the check does not follow, so it says nothing about them.
  Offline: `agc_unified_spill_check_tests <pipeline cache files>` prints the verdict of each file.
  Tests: `agc_unified_spill_check_tests`.

- **I37. A shader's compressed descriptor also says where a picture's DCC is.** Symptom (Astro Bot, 26 Dec): in single
  frames everything solid is black while sky, dust and menus are right, up to 113 times a minute in the desert.
  Cause: the game clears its scene picture by filling its DCC, and moves that DCC to other memory between frames. The
  driver learned the place only when the picture was next drawn to. The deferred lighting writes the picture from
  compute, through a compressed descriptor that names the new place, before any draw. The clear was still unclaimed
  then, and the first draw after the lighting (the sky) claimed it and wiped the lit picture. In a log of 1,546
  frames the place moved in 12; in 7 of them the clear came too late, and never in the other 1,534.
  Rule: before a shader uses a record through a compressed colour descriptor, the target's DCC follows the
  descriptor, a clear already written there is claimed, and it is applied before the shader runs. A target whose
  place another target took stays known, for the place a descriptor names later.
  Where: `MetadataClears::NotePlace`, `noteMetadataPlace` in `DrawRecorder/Hazards.cpp`, asked at the four image binds. An address and place already seen cost one compare.
  Tests: `agc_unified_metadata_clears`.

- **I38. A write of only the stencil plane must not cost a depth record its depth.** Symptom (Stray, 26 Dec): in game
  only coloured fog and button prompts are drawn; plants, pipes and cats are missing.
  Cause: the game draws its scene depth, then clears the stencil plane of the same target from compute in the middle of
  the frame. The driver retired the whole depth record for that write, without saving its drawn depth. Everything after
  (lighting, reflections, fog) then read depth from old memory: zero, infinitely far. Lighting skipped the scene and
  the fog covered it.
  Rule: a colour or storage write that covers only a record's stencil plane keeps the record. Its unsaved stencil is
  dropped, so an old copy cannot overwrite the new one; stencil reads use the written image; the next use as a depth
  target seeds only the stencil plane. A write that touches the depth plane still retires the record.
  Where: `DepthRecords::RetireOverlapping`, `DepthRecord::MoveStencil`, `DepthRecords::At`, `startDepth`.
  Tests: `agc_driver_recode_image_round_trip` (needs a GPU).

- **I39. A picture that was never drawn to can still be cleared through its DCC.** Symptom (Stray, 26 Dec): the start
  screen is plain white and the save screen grey behind the text; in some runs the opening cutscene is black.
  Cause: the game clears its separate transparency layer to "black, alpha 1" by filling its DCC, draws nothing into
  it when there is nothing transparent, then multiplies the scene by the layer's alpha. The driver kept DCC places only
  for pictures that had been colour targets, so the clear was lost, alpha read 0 and the scene became black. Whether
  a scene was hit depended on where the game had placed the layer.
  Rule: a compressed colour descriptor of an unknown picture is checked against the early metadata writes. If one
  covers the DCC it names, the picture becomes known with that place and the clear is applied before the shader reads
  it. Without such a write nothing is stored, and the picture is asked about again only after a new early write.
  Where: `MetadataClears::NotePlace`, `MetadataClears::PlaceIsSettled`, `noteMetadataPlace`.
  Tests: `agc_unified_metadata_clears`.

- **I40. A load must never be compared with guest contents that are older than the GPU copy.** Symptom (Stray,
  26 Dec): the start and save screens are a photographic negative (white background, dark logo).
  Cause: a render target is written back into the GPU copy of guest memory only; guest memory keeps the bytes from
  before. The game then freed the target and loaded its colour table there. On pages shared with GPU writes the upload
  sends only bytes that differ from the old guest contents, so the table's zeros were taken for unchanged and the
  target's white (0xff) stayed in their place: every 0 in the table read 255. Metadata set to 0xff after a clear has the
  same effect. A file load over a page with finished GPU writes that had not landed did too, and the landing could
  even put the GPU's old byte over the loaded one.
  Rule: whole pages changed by a write-back or a metadata fill are marked, and the next CPU change to a marked page
  sends the whole page. A host write into a GPU-owned page lands that page's finished GPU writes first. Pages that are
  only partly covered keep the byte comparison, because their other bytes may still be live.
  Where: `noteWrittenBack`, `PageTable::NoteMirrorAhead`, `MemoryCore::narrowShared`, `MemoryCore::PrepareHostWrite`.
  Tests: `agc_unified_gpu_written`.

- **I41. GPU content starts only on pages already taken from the CPU.** Symptom: an image or depth buffer drawn once
  into fresh memory loses its content one use later; log line "first record seeded again after a CPU write into its
  planes" although the CPU wrote nothing.
  Cause: when the GPU was the first user of some memory, its bytes were uploaded but the pages stayed marked as changed
  by the CPU. The next consume reported a change that never happened and put the old bytes over the GPU's result, or
  dropped the colour or depth record and filled it from memory again.
  Rule: a full walk that serves guest memory, and the start of a colour or depth record, take the pending CPU pages of
  their range first.
  Where: `takeDirtyIn` and `StartGpuContent` in `RouteMemory.cpp`, `startCleared`, `startDepth`.
  Tests: `agc_driver_unified_atomic64`, `agc_driver_unified_depth_drawn` (need a GPU).
- **I42. Bytes the driver stores into guest memory only are sent with the next CPU change of their page.** Symptom
  (Stray, 26 Dec): the GPU device is lost 10 to 16 s after start in about one start in four, in the exposure draw
  `baa9dd2702665495`, whose loop count is a constant. Guest memory held `0x000003fc`, the GPU copy `0x280003fc`.
  Cause: a finished batch's label is stored into guest memory through the second view, so the page stays clean and the
  GPU copy keeps what the label covered. The game then reused the page for constants. The old contents for the byte
  comparison were taken after the label, so a new byte equal to the label's was taken for unchanged and never sent.
  Rule: every store the driver makes into guest memory through its own view notes its exact bytes, before and after the
  store, and the next CPU change of that page sends them whatever the comparison says. Only those bytes: the rest of the
  page may be newer in the GPU copy (I40).
  Where: `NoteViewWrite` in `GuestMemory.cpp`, `MemoryCore::NoteStoredBeside`, `MemoryCore::narrowShared`.
  Tests: `agc_unified_gpu_written`.
- **I43. A block-compressed texture and its quarter-size texel view are one content.** Symptom (Stray, 26 Dec): pipes,
  ground and walls get no baked light, the auto-exposure then turns the background white. The lightmap atlas
  (8160x8160 BC3 at `0x2075520000`) read as black.
  Cause: compute program `9094a54de3d76838` writes the tiles through a 2040x2040 view with one 16-byte texel per block.
  The rule that keeps a GPU-written record beside a read of another size took the two for unrelated, so the texture was
  filled from old memory. A later write would have started its new record cleared and lost the earlier tiles.
  Rule: two keys with the same place and size, one of them block-compressed and the other with one texel per block, are
  the same content. A read hands the writer's record over, and a writer's record starts from the older content, never
  cleared.
  Where: `Images::SameBlockTexels`, `keepsBlockTexels`, `holdsBlockTexels`, `ownedRecord` in `DrawRecorder/Surfaces.cpp`.
  Tests: `agc_unified_images`.
- **I44. A descriptor-list index clamped with max is known before the shader runs.** Symptom (Age of Mythology, 26 Dec):
  buildings and watchtowers show only their roofs, other parts are collapsed to thin lines.
  Cause: the game poses its models in compute and picks each source buffer from one global descriptor list, with the
  entry index clamped by `s_max_i32(index, 0)`. The evaluators that work out descriptor addresses on the CPU knew min but
  not max, so these buffers were never declared as read. Their pages were not in the GPU copy when the dispatch ran and
  read as zero. The game poses a static building once, so the zeros stayed.
  Rule: every evaluator of descriptor addresses knows both min and max, signed and unsigned: `SrtEvaluator`, `SrtTape`,
  `IsRuntimeUniformOp` and the driver's `ReadLists`. An operation one of them lacks is a buffer uploaded too late.
  Entry 0 of that list is filler, all ones, and absent textures land on it: an all-ones entry is an empty image for a
  sampled read and names no buffer. An all-ones entry that is written stays an error.
  Where: `unboundListSlot` in `ResourceMaterializer.cpp`, `Heap::NullImageWords`, `Resolve::KnownBufferSpan`.
  Tests: `agc_shader_memory`, `agc_unified_replay`.

- **I45. Video memory stays under a limit, and what is given up waits for the GPU.** Symptom (Astro Bot, 27 Dec): 14.9 GB in
  use when a level loads, frames of over a second, and out-of-memory handling in the middle of a frame.
  Cause: images of the old scene stayed until an allocation failed, every image unpacked in a batch had its own temporary
  buffer (2.8 GiB in the loading frame), and the mirror under filled images was unbound late.
  Rule: the limit is what a PS5 gives a game (12.5 GiB), or the card less 1 GiB below 12 GB. Relief starts at two thirds
  with what is unused for 30 s and is spread over many frames, because dropping 400 MiB at once costs a frame of 180 ms.
  Below 92 % of the card's budget only images and parked images not used for half a second go: taking those in use makes
  the game fill them again every frame (007: 40 GB unpacked in 15 s instead of 14 to 28, about 1 ms a frame).
  An image given up goes through `evictedHold`, so the batches that may read it finish first; only the out-of-memory path
  frees at once. An image only the GPU holds is never taken. A temporary buffer is used again within a batch only after the
  copies out of it and a barrier from copy and compute to compute. The mirror sweep keeps its floor of 8 frames.
  Where: `ImagePool::relieve`, `SurfaceTable::RelieveIdle`, `ScratchReuse`, `releaseQuietMirror`.
  Test: `agc_unified_images`.

- **I46. A replayed draw reads the guest's memory once, and checks all of it before it builds anything.** No picture fault
  stands behind this one; it holds the conditions of lane plans that share their inputs (`DrawInputs`, `StageInputs`,
  `WordMemo`, `ReadLists::GuestPageCache`).
  (a) Words, decoded buffers and page states read for one plan may serve the other plans tried for the same draw, never
  another draw: `DrawInputs::Begin` and `GuestPageCache::Restart` start each draw empty. A word the GPU may still write
  is never served from the memo without the written check of its page.
  (b) Every stage's inputs and read lists are compared before the state and the result are filled in, so a plan that does
  not fit leaves nothing behind for the next one.
  (c) Clear colours and the base vertex are data: they are not part of the structural key,
  and so they must be taken from the draw at hand (`takeClears`), never from the plan.
  Tests: `agc_unified_replay` (`testSharedInputs`), `agc_unified_struct_key`.

- **I47. A buffer write of a draw orders only the draws after the game's next synchronisation.** No picture fault stands
  behind this one; it holds the conditions of the steps of a pass (`PassAccess::step`, `PassHazards`).
  Astro Bot's flight wrote one 128-byte buffer from 900 draws a frame, and each of them ended the render pass.
  (a) A step is `Operation::barrierEpoch`: everything that is not a draw, a dispatch or plain register state starts a new
  one, every submission too. Within a step the console does not order draws against each other's buffer writes either.
  (b) A draw with a primitive-ordered pixel shader (`DB_SHADER_CONTROL` bit 16) is a step of its own: there the console
  does order.
  (c) Buffer ranges and images a draw stores have steps (`PassHazards::ImageUse`), and with one image layout the depth image of the
  pass has them too (I98). Colour targets and other sampled images still end the pass as before, and so do our own copies, uploads,
  clears and dispatches.
  (d) Accesses of a finished step stay held until the pass ends, so a read two steps later still waits. Step 0 means
  "order against everything"; other queues and the switch use it.
  (e) A draw counts as writing anywhere only if a store of its shader cannot be traced to a known buffer
  (`shaderUnattributedBdaAccess`) or its resources are incomplete.
  Tests: `agc_pass_hazards_tests` (`testSteps`, `testImageSteps`), `agc_unified_decoder_tests` (`testDrawsOfOneStep`).

- **I48. Draws are replayed on the builder threads, and only the commit order makes them real.** No picture fault stands
  behind this one; it holds the conditions of `holdDraw`, `sendHeldDraws` and `replayHeld`.
  (a) A builder reads only the job's own copy (`JobState`, the patch words, the submission), never the live state
  of the decode lane: the lane is already further on.
  (b) What a draw leaves behind for later ones (written targets, writers, its pipeline) is noted when it is committed, in
  queue order (`finishReplayed` from `commitJob`), never on the builder.
  (c) Held draws are sent before every operation that is not a draw or a marker, and before every path that waits for
  builds or hands a draw over directly. A held draw nobody sends would stop the queue.
  (d) Every queue but queue 0 waits for its own recording (`awaitOwnRecord`) and replays on its lane, because there the order of
  reading matters.
  (e) A replay that fails falls through to the full build in the same job, so the place in the queue stays the same.
  (f) A lane with too many unfinished draws waits until there is room again, not for the lock of the thread that commits
  (`awaitRoom`). Whoever takes a finished draw out of the list says so (`noteRoom`).
  Test: `agc_unified_replay` (`testHeldBatch`, `testOrder`).

- **I49. The store of record plans gives up a few plans at a time.** Symptom (Astro Bot, 27 Dec): in the flight one frame of
  about 100 ms every 2.5 to 3 s. Cause: 880 plans a frame were learned under keys that never came back, and at the limit
  of 65,536 `Store::Learn` threw all of them out at once on the recorder.
  (a) At the limit `Store::evict` drops at most `EvictBatch` plans, idle ones first; the end of a frame drops at most
  `EndFrameBatch`. Nothing on the recorder frees a whole store at once, except when the device goes away.
  (b) A frame learns at most `NewKeysAFrame` plans under keys not seen before; the others are learned when they come back
  (`Store::TakesKey`). Learning everything a frame later costs hits instead:
  in Stray 62 instead of 76 % served.
  Tests: `agc_unified_record_replay` (`testStoreAtItsLimit`, `testSeenKeys`).
- **I50. A new version of an image table costs its changes, on every thread.** Symptom (Age of Mythology, 27 Dec): tables of
  17,000 images, 17 new versions a frame with about 5 changed images each, and each version was searched, sorted and copied
  whole: 1 ms in the ordered commit and 0.5 ms on the recorder. Frame 30 -> 21 ms once all of the following held.
  (a) The builder hands its change list on (`PreparedTables::parent`, `changedElements`, from `PatchImageTables`). The mirror
  uses it only when the parent is still the one held under its address (`listedParent`); otherwise it compares as before.
  An element that is written and not listed shows the image of the version before: every write in `TablePatcher` lists its slot.
  (b) An element keeps its position in `Mirror::deferred` while its content stays (`placeElements`); only `index` changes.
  Nothing may read a position as a map index. `changed` names every position below both sizes whose content differs.
  (c) Tables of different shaders are different chains and get a lineage each (`opensLineage`). In one lineage their orders
  drift apart and the recorder compares and binds thousands of images again (recorder 14 -> 49 ms). A new lineage copies the
  bound images of the table it was made from and then has to enter every record in `recordTables` under its own group, drop
  `overwritten`, and look at all unbound elements again: otherwise a retired image stays bound.
  (d) `owners` and `records` are shared between versions in chunks (`SharedColumn`). Read with `[]`; write only with `At`,
  `Take`, `Clear` or `Extract`, which copy a shared chunk first. `std::move` out of `[]` compiles and only copies.
  (e) An element whose slot changes gives up its owner block even when record and device stay (`ownerRuns.Take`).
  (f) The address list of a table (`uses`) may be too large for at most 256 versions, never too small (`followUses`).
  (g) What changed in memory comes from one reader of the change log (`Tables::ChangeFeed`), not from a search per table. A table
  remembers the position the reader had reached at its last bind; the memory of an element is watched from the moment it is placed.
  Notes that were overwritten before they were read, or places dropped for newer ones, make every older position unknown, and such a table
  is checked whole once. The reader never moves past a note that is still being written (I56).
  (h) `ElementIndex` owns the places of the elements. An element moves with `Move`, and `Settle` runs once per bind.
  (i) The slots of a bound map are patched into a copy of the last ones (`tableTail`) only if the words between them are the same
  (`Mirror::keepsTail`) and every slot that changed since is in the bind's own list. Whatever changes a slot elsewhere, moves elements
  to other positions or binds without a tail drops the kept one (`tail.reset()`).
  Checks: `APS5_RECODE_TABLE_CHANGES=compare`, `APS5_RECODE_TABLE_TAILS=compare`; `[recode-table-change-missed]` and
  `[recode-table-tail-differs]` never appear. An element whose change the bind before already took is not a missed one: while a large note
  is being written, the settled number (I56) stays below smaller ones that are done, so they are looked at twice (`takenBefore`).
  Tests: `agc_unified_table_mirror` (`testListedChangesBuildTheSameMirror`, `testEveryChainHasItsLineage`,
  `testMirrorsListWhatChangedSinceTheOneBefore`, `testSharedColumnsMatchPlainVectors`, `testOwnerRunsMatchTheirElements`),
  `agc_shader_memory` (every changed element is listed).
- **I51. A descriptor table that was written again costs its changed records.** Symptom (Age of Mythology, 27 Dec): the game writes
  a table of 65,000 descriptors whole, about four times a frame, for a few new entries or none. One builder read, walked and
  indexed all of it again (2.4 ms) while the others waited on it (25 ms of builder time a frame). Frame 21.6 -> 17.2 ms.
  (a) `ShaderMemory::refreshWords` compares only the pages written since the table's stamp, in place. The new stamp is taken
  before that question; taken after it, a write in between would be hidden. No answer (pending GPU writes, refused stores, another
  allocation layout, a table followed by `TableUpdates`) means the whole table is read as before.
  (b) `TableSnapshotter::Patched` changes at most 64 records of a copy. The version before is shared and never written.
  (c) Every descriptor in a table is used by a record and is there once. A slot nobody uses is taken again or closed by the
  last one: a descriptor left behind would bind an image the game has freed.
  (d) Only for tables without poisoned records: there a record's place in the words is its number.
  Test: `agc_shader_table_page_compare` (300 random changes against guest memory).
- **I52. Memory that shaders count in stays in video memory.** Symptom (Astro Bot, 27 Dec): two light list shaders of 32,400 groups
  took 4.3 ms each. Every group adds to a counter in the GDS, and the GDS was imported host memory, so each add crossed PCIe
  (about 130 ns, one after another). GPU 37.9 -> 23.8 ms a frame; the parts before the flight went from 18-28 to 16.7 ms.
  (a) `Gds::ForGpu` gives shaders and recorded transfers one device buffer. The host copy is old from then on: nothing may read or
  write the GDS address on the CPU without `Gds::ForHost`, which copies it back in stream order.
  (b) A packet that touches the GDS and is not recorded (`COPY_DATA`, a refused `DMA_DATA`) first gets that copy, then `landNow`
  settles before it reads or writes. The next shader copies the GDS in again.
  (c) A transfer is recorded also when the recorder is idle; on the CPU it would use the old host copy.
  Check: `agc_driver_recode_gds_copy_order`; "copied in ... back out" in the loop's report.
- **I53. A draw pack is used only while everything it was made from still holds.** No fault yet, a new path (27 Dec): a builder lays
  out the words, push data, buffer places and small constants of up to 16 draws in advance (`DrawPacks`), and the recorder asks
  once whether all of it still holds instead of building every draw. Each rule guards a case that would give a wrong picture
  without any error.
  (a) The first draw of a pack asks for all its draws at once (`askPack`): inputs, reads and the constants the builder left
  open. While the open pass holds writes, only draws of the same step are asked together.
  (b) The stamp and the number of waits released by the CPU are taken before the first constant is copied. After a release the
  recorder places all constants of the pack itself; after a driver store, a GPU write or a pending write on a page, those on that
  page. A write of the game that the driver only finds later came before the submission and does not count: it is noted with
  `ChangeLog::NoteCpuFound`. Every real change must use `Note` or `NoteCpu`, or `StoredSince` misses it.
  (c) When the joint question fails it is split in halves until the bad ranges are found. Only draws that use one of them take
  the usual path.
  (d) Ranges checked early belong to the pass: `chainOwed` goes into the next `ContinueDrawPass` and is cleared only when that
  accepts it. When it refuses, the pack is asked draw by draw.
  (e) An answer is good for one `chainRangesEpoch`. Whatever clears or removes checked ranges has to raise it.
  (f) The memory a pack was copied into is kept by the batch that uses it (`recorder.Keep`), and nothing is written to it after
  `Detach`, which waits for builders that still write.
  (g) A pack holds draws of one thread, but not always in the order of the stream: a thread that commits between two draws it builds ahead puts
  both kinds into one pack (I69 c). The recorder therefore remembers draw by draw what it asked for (`PackUse::Asked`), never "up to here".
  Found by the stress test of I74 before it was in any release: about 5 of 13,000 jobs read the buffer of a job from an older pack.
  Stream memory stays on the usual path; so does a draw whose layout key differs from the recorder's.
  (i) Draws that write join packs if every written range is named, at most 8 a draw, and every written known buffer holds one of them.
  The recorder still compares each range with those of the setup (I25 i) and fills in the buffer's address (`notePackWrites`). Constants
  copied early stay right: the range is registered before the setup opens, so its pages count as written by the GPU when the pack is asked.
  (j) Indirect draws join if their arguments lie in memory. The arguments are asked for with the pack and
  copied by the recorder per draw, as without a pack. Draws without a stored plan join no pack: packing them at the commit step made
  Astro Bot, 007 and Age of Mythology 0.2 to 0.6 ms a frame slower (27 Dec, switched inside one run).
  (k) A vertex range without a limit is cut short while it lies in stream memory. Such a draw joins no pack: the memory may stop being a
  stream before the draw is recorded, and then the range is longer than the pack's. The self-check found it in Stray (1 of 1,256 draws).
  (h) The ranges belong to one memory map. After any change of it (`GuestAllocationsGeneration`) the pack is not used: a vertex
  range without a limit ends where its allocation ends, and that end may have moved.
  Switch: `APS5_RECODE_DRAW_PACK=0`. Check: `APS5_RECODE_DRAW_PACK=compare:16` builds every 16th packed draw both ways, draws the
  usual one and prints `[recode-draw-pack-differs]`. Tests: `agc_unified_draw_packs` (3,000 random draws, two threads),
  `agc_unified_events` (writes found late).
- **I54. A memory copy in the command stream reads and writes like a dispatch.** Symptom (Stray, 27 Dec): one copy of 125 KB a frame,
  the game's texture feedback, kept the recorder waiting for the GPU for 14.3 ms, half of the frame. Found with it by the new test, not
  seen in a game: an image kept its old content after a copy over its memory, and a copy out of an image's memory gave old bytes.
  Cause: a copy of more than 64 KB whose source the GPU had just written was made by the CPU after the GPU had run dry. The CPU copy
  neither wrote back images over its source nor told the image tables that its destination had changed.
  Rule: (a) A copy whose source is still in flight, or that touches the memory of an image the GPU wrote, is recorded in stream order.
  (b) Before it, both ranges are registered with the write tracking (`ServeOwned`), CPU changes of the source are taken, images over the
  source are written back, images over the destination handed over, and waiting uploads recorded.
  (c) It stays with the CPU, after settling, while a label is pending over one of the ranges, when the source holds label bytes that
  exist only in guest memory (I42), when the ranges overlap each other, when one has no place in the mirror, above 16 MiB, and for GDS.
  (d) Its result lands in guest memory before the labels of its batch.
  (e) The copy, and every other store the driver makes itself (`NoteDriverStore`), goes into the change log as new content
  (`NoteCpu`): games move textures this way, and only such a change wakes a placeholder (I20) and refreshes a speculative image.
  Result: Stray from 33-35 to 24-26 ms a frame (60 to 110 s of the replay); its GPU sets the pace now. 007 and Age of
  Mythology make no such copies, and the sources of Astro Bot's were written by the CPU only.
  Where: `landNow` in `RecordLoop/Stores.cpp`; `CopyInMirror`, `ReadForCopy` in `DrawRecorder/MirrorStores.cpp`; `ImagesBesideCopy`, `YieldToCopy` in
  `DrawRecorder/Ghosts.cpp`;
  `MemoryCore::HoldsStoredBeside`. Switch: `APS5_RECODE_NO_COPIES_IN_MIRROR`. Counters: "copies" in the `[recode-loop]` line.
  Tests: `agc_driver_unified_memory_copy`, `agc_driver_unified_memory_copy_on_cpu` (need a GPU).
- **I55. Old depth is never saved over memory that was written after its last draw.** Symptom (Stray, 27 Dec, seen once in about 20
  runs, with the first build of I54): the level stays blown out to white and cyan for the whole run. The fault below is proven by its
  test; that it caused this run is likely, not proven: the save of a freed shadow map fell together with the start of the fault.
  Cause: the game frees the shadow maps of one scene and moves textures of the next into their memory. Before anything reads or writes
  memory under a depth record, the record's drawn planes are saved whole. Nobody asked whether that memory had been written since,
  so 2 MB of old shadow map went over new textures. Colour records always asked (`ChangedSinceWrite`). It is no rare case: with the
  rule in place, one Stray run of two minutes held back 5 such saves.
  Rule: (a) whoever saves a depth plane asks `unsavedPlanes`. It takes the CPU changes of the plane's memory first and drops the planes
  whose memory was written after their last draw (`DepthRecord::UnsavedIn`).
  (b) "After" holds only if earlier writes were seen before the draw. A page the game writes often stays open and is compared once a
  frame or when something reads it, so `startDepth` looks (`takePlaneWrites`) before a depth target is used. Without it a write from
  before the draw is found at the save, and the new depth is thrown away.
  (c) A record that another one replaces is no longer told about CPU writes. `startDepth` looks for them on its behalf before the new
  content starts, since `StartGpuContent` uses them up.
  Where: `writeBackDepthRecords`, `seedFromPredecessors`, `startDepth` in `DrawRecorder/DepthRecords.cpp`, `handOverForWriters` in
  `DrawRecorder/Hazards.cpp`; the save at a
  device change (`WriteBackAll`) always did (a). Counter: "drawn planes not saved over newer memory" in the `[recode-record]` report.
  Tests: `agc_driver_unified_depth_reused` (needs a GPU: shader read, copy out, copy in, and draws over CPU bytes with the page often
  written or not and the record replaced or not), `agc_unified_depth_htile`.
- **I56. "Seen up to here" covers finished notes only.** No picture fault is tied to it; found on 27 Dec while the self-check of I50 (g)
  was looked into. The change log gave a note its number first and marked the memory afterwards. A reader that took the number in between
  looked, found nothing, remembered the number and never heard of the change: an image kept its old content until something else changed
  it. In the stress test about 36,000 of 40,000 notes were lost, because a look overlapped nearly all of them; in a game it takes a coincidence of about 0.1 us.
  Rule: (a) Whoever looks for changes and remembers where it stood takes `SettledSerial()` before the look: the number just below the
  lowest note that is still being written. Every writer announces a lower bound of its number in its own slot (`writing`) before it takes
  the number, so the answer is exact without waiting. A shortcut that says "nothing new at all" compares with `Serial()` and stores
  `SettledSerial()`. Waiting for the writers and answering 0, "not known", when that takes too long is no way out: the asker then looks
  at everything again.
  (b) Content the GPU has just drawn is stamped with `Serial()`. An older number would make the driver's own earlier notes look newer than
  the picture and throw it away.
  (c) The list of recent notes shows a note only after its marks are written, and `ChangeFeed::Pull` stops at an unfinished one.
  (d) A mark never goes back: a writer that was held up and comes after a newer note doesn't lower its number (`noteBucket`).
  Where: `ChangeLog` in `Events.cpp`. Users: image refresh, sampled image memos, held tables, table mirror, read lists, captures, draw
  packs, tiling. Test: `agc_unified_events` (`testALookNeverPassesANote`).
- **I57. The marks of the change log answer exactly, and places far apart never share one.** No picture fault behind it. A mark covers 64 KiB,
  so a small image next to memory that changes all the time looked changed at every check, and the exact answer came from walking back
  through the list of recent notes: 1.5 ms a frame in Astro Bot. The marks also folded all addresses into 16 GiB. The games spread their
  memory wider than that (Astro Bot over 3 such ranges, 007 and Stray over 5), so writes in one range looked like changes in another. The list
  knows full addresses and hid it from the images; the first exact marks trusted the folded place and loaded 10,000 to 24,000 images per
  10 s again for nothing (2,000 before), 1.5 ms a frame on the recorder and 2 ms on the GPU.
  Rule: (a) Every 64 MiB of address space that are written or watched get marks of their own (`Window`, up to 1,024, made at the first note;
  later ones share the last place, which is safe but coarse). `windowOf` gives the place, also for the region numbers of `AppendRegions`.
  A note wider than 16 GiB counts everywhere (`widest`).
  (b) Each mark keeps its last 8 notes with their parts in steps of 256 bytes, their number and a tag of their owner (`ChangeLog::Parts`).
  They are written and read inside the version window of the mark. For each of its 16 pages it also keeps the number of the last note
  that touched it.
  (c) They answer only what they know: "unchanged" needs one kept note that is not newer than the question, or fewer than 8 notes ever.
  "Changed" needs a newer note in a step that the question covers whole. A newer note with the asker's own tag proves nothing, since tags
  collide. Then the page numbers may still answer "unchanged", if no page of the question was touched since. In all other cases the list
  decides as before, and that walk takes up to 0.1 ms: a busy page beside an image used to cost it at nearly every look.
  (d) A note that covers a whole block of 1 MiB is kept at the block alone and always counts as a change. A block that a note covers only
  in part must be marked piece by piece: the block mark used to stand for those too, and a neighbour of the note then looked changed.
  (e) "Was this stored over since?" (`StoredSince`, asked for the constants a builder copied ahead, I53 b) has page numbers of its own, which writes of
  the game that are found late do not move. Until 28 Dec it answered for the whole 64 KiB: in Astro Bot every label and clock stamp made the
  recorder copy the constants of the pages around it again, 6,600 copies a frame.
  Before a change to the marks counts as right, `APS5_RECODE_CHANGE_PARTS=compare` has to report 0 missed and 0 invented changes in a
  game (`[recode-events]`). Astro Bot's first 78 s on 27 Dec: 0 and 0 of 35,254; with the folded marks 103,423 of 136,193 were invented.
  Where: `ChangeLog` in `Events.cpp`. Switch: `APS5_RECODE_CHANGE_PARTS=0`. Test: `agc_unified_events` (`testStoredPagesAnswerLikeAllNotes`, `testPartsAnswerLikeAllNotes`, 80,000 random notes and questions over three ranges against a search through all
  notes; `testPlacesFarApartAreToldApart`; `testMoreWindowsThanPlaces`).

- **I58. The targets of a pass are noted as written again only after somebody else touched their memory.** No picture fault behind it. Every
  draw used to note its colour and depth targets again as soon as anything anywhere had been noted, about 400 times a frame in Astro Bot
  at 2.7 us each, only so that the picture stays newer than that other note.
  Rule: (a) A later draw of the same pass skips the note if no image was made or retired, no depth record changed, the image is still marked
  as drawn by the GPU, and nobody else noted a byte inside it since the last look (`noteDrawWritten`, `looksCloser`).
  (b) "Since the last look" is the settled number taken before that look (I56). A note of somebody else over the target must always lead to
  a new note and a new stamp, or the picture looks older than that memory and is thrown away.
  Where: `noteDrawWritten` in `DrawRecorder/Draws.cpp`.

- **I59. What the recorder took from its queue belongs to it alone.** No picture fault behind it. The recorder used to lock the queue for every
  operation, against all threads that push. It now takes everything that waits in one step and works through it (`takeWaitingLocked`).
  Rule: (a) Only the thread that pops may touch `taken`; the scans of leading operations (`ForEachLeading`, `CollectLeading*`) read it and
  belong to that thread too. All others see `items`, `left` and the submission at the front.
  (b) `hasFront` becomes false only under the lock and only when both lists are empty, or a push could be missed.
  Test: `agc_unified_record_queue` (`testABurstIsTakenWhileOthersPush`).

- **I60. A GPU write into pages that the CPU has open changes nothing about them.** No picture fault behind it. A shader's write to a small
  block (indirect arguments, counters, small results) mostly lies in pages that the CPU writes too. Such pages stay the CPU's, so the note
  has nothing to change. It still took the memory core's lock, and waited there for the fault handler and the change walks.
  Rule: (a) Without the lock only if no page of the range is watched (`HasWatchedIn`), each page covered in part is known and
  `CpuClean`, `CpuDirty` or `GpuOwned`, and all pages covered whole belong to the GPU already (`GpuOwnedQuiet`). Then the answer is the
  one that `TakeForGpu` and `Register` would give: nothing taken, nothing uploaded, no protection changed.
  (b) A page covered whole that the CPU still owns always goes the usual way. It has to be protected before the GPU writes it. The build of
  12 Dec that called such pages taken (`GpuOwnedOrUnchangedOpenQuiet`) never landed their writes, and 007 stood still at 110 s.
  (c) The order against uploads and landings comes from the write log (`GpuWritten`), never from this lock: a consume announces itself
  before it reads the log (I18), and a landing takes its pieces out of the log before or while it writes them. Keep it so.
  Where: `PageTable::OpenForGpu`, `MemoryCore::takeViewed`. Switch: `APS5_RECODE_OPEN_TAKE_LOCKED=1` (always lock), `compare` (locks, and
  reports every write the locked way treats differently). Test: `agc_unified_page_table` (`testOpenGpuWritesChangeNothing`, 24,000 random
  looks against `TakeForGpu`).

- **I61. A title never gets a longer lead over the recorder than one frame.** The driver holds the title's thread at every submission with a
  flip until the flip before it was reached. Two games depend on it (27 Dec, tried with a longer lead):
  Astro Bot keeps three sets of per-frame memory and resets a label for the frame after next. With two flips of lead it did so before the
  recorder had passed the wait for the old value, and queue 0 stood still for good. Age of Mythology keeps two sets; with one flip of lead
  it lost the device in the first such frame.
  Rule: (a) The submission is queued before the title is held (`QueuesFlipsFirst`), never the other way round: otherwise the lanes have
  nothing to do while the title waits, and lane, recorder and title run one after another.
  (b) The hold ends when the last flip is **recorded** and the one before it is finished on the GPU (`awaitedSerial`), or when queue 0 waits for memory only the title writes. Until 29 Dec it lasted until the last
  flip was finished on the GPU too, 5 ms a frame in Astro Bot. Do not shorten it further. `APS5_RECODE_RELEASE_RECORDED_FLIPS=0` brings the old end back. A flip from the CPU (`cpuFlip`) still waits before it is accepted.
  (d) A submission with a packet behind its flip (`trailsItsFlip`) is waited for in full, its own writes included: a title that stores a label there reads it as soon as it goes on. Before, such a packet
  was not waited for at all.
  (c) Whoever wants more frames in flight first has to make every read of the title's memory and every wait independent of what the title
  writes later.
  Where: `holdFlipBehindWorker`, `holdFlipBehindWork`, `finishTrailingFlip` in `Submission.cpp`. Tests:
  `agc_driver_flips_queued_first`, `agc_driver_unified_flip_lead`. Tool: `APS5_RECODE_LOOP_TRACE`, `scripts/looptrace.py`; `[recode-frame-gaps]` says how long the title
  is held.

- **I62. A block of draws is recorded in one go, but every draw of it is still asked about.** No picture fault behind it. Draws of one pack that
  lie behind each other in the queue are recorded without going back to the loop between them (`Record::RecordChainedRun`). The first one takes the short path as before (I25). What is the same for the ones behind it (the targets count
  as drawn and written, extents, counters) happens once, at the end of the block (`endRun`).
  Rule: (a) A draw follows only with a setup the pass still holds, is neither indirect, predicated nor guarded, and turns on no depth or
  stencil write that the pass has not noted yet (`Follow::allowed`). If it writes buffers, they have to be ranges the setup registered (I69).
  Everything else ends the block and takes the usual way.
  (b) Nothing else may be recorded or asked between the draws of a block: "what was drawn so far" is right again only after `endRun`.
  (c) A draw that fails inside the block counts as dropped only if its commands had begun. If not, it goes the usual way.
  (d) The queue hands operations out where they lie (`Next`, `Following`, `Skip`). They stay valid until the recorder's burst ends, then the
  reaper frees them. Passed ones wait in `Passed()`, a list: a vector would copy them when it grows. Only the thread that pops may hold
  such a pointer.
  Tests: `agc_unified_record_queue` (`testDrawsOfABlockFollow`, `testBlocksAreTakenWhileOthersPush`), `agc_driver_unified_draw_runs` (every
  pixel of 3,072 draws, needs a GPU).

- **I63. The key of a stored plan holds what decides, not what varies.** No picture fault behind it. A plan is replayed when the words its draw
  reads from memory match the plan's key. Until 28 Dec that key held the length of every constant buffer and all words of every texture. In
  Astro Bot draws with one shader differ in just these, even in the number of a usage counter that every texture has, so the 32 plans of a
  key pushed each other out and 13 % of the draws were built from scratch.
  Rule: (a) The length of a constant buffer is data (`LeafKind::Size`) unless the shader's own address arithmetic uses it. Empty against not
  empty stays a key: an empty buffer names no memory.
  (b) Of a texture these bits are data (`ImageKeyBits`): address, width, height, first and last level shown, highest level, usage counter.
  Format, type, channel order, tile mode, minimum level, layers and metadata stay keys, because the shader variant or the binding depends on
  them.
  (c) That holds only for textures the shader samples as plain 2D, without depth compare, gather with a level, single-level conversion or a
  table (`resizesFreely`), learned as a plain 2D texture (`keepImageKeys`), on devices that take a view's minimum level themselves
  (`AllowImageSizes`).
  (d) A replayed draw with another texture takes all words of the request and asks for its memory the way the full build does
  (`Live::imageSpan`). If the learned request was not the plain descriptor, or levels change under unnormalized coordinates, it is built.
  (e) With pipeline libraries a shader gets a copy of each texture descriptor as data. The copy keeps the size of the learned texture. No
  shader reads that, only format, type and channel order. Whoever lets a shader read more has to patch it in `RefillTemplate`.
  Tests: `agc_unified_read_list` (`testKnownBufferLength`,
  `testImageSizes`), `agc_unified_replay` (`testResizedImage`).

- **I64. A command lane keeps what no packet has touched.** No picture fault behind it. Lane 0 computed every part of a draw's key and copied
  every register for each draw (25 of 31 ms a frame in Astro Bot, 17 after it).
  Rule: (a) Every packet that writes registers marks their banks (`touchedBanks`, `markDirty`). The next draw or dispatch raises the version of
  each marked bank (`takeVersions`), and a key part or shared copy is good for one version. A new packet that changes registers has to be in
  `touchedBanks`; so has anything that swaps them (`ScopedDrawRegisters`).
  (b) A job holds its own copy of the shader registers and shares those of the context and user config (`JobState`, `SharedBanks`). The whole
  state is put together only for a draw that has to be built. A shared copy is never written and never asked for its fingerprint, since that
  writes into it.
  (c) The register key of a draw is computed only for the record verifier, its only reader (`SetKeys`).
  Switch: `APS5_RECODE_KEEP_REGISTER_KEYS=0`; `compare` computes everything again and reports differences. Test: `agc_unified_struct_key`
  (`testKeptPartsEqualFreshOnes`, 160,000 random packets).

- **I65. A builder takes a draw's memory and pipeline ahead, and the recorder asks for both again.** No picture fault behind it. `rc ahead` did
  this alone for every draw (17.6 ms a frame in Astro Bot) and ran so close to the recorder that the recorder met changed memory first and
  ended the pass for the upload. Now the builder that has replayed a draw does it at once (`Record::PrepareOnBuilder`, called in
  `replayHeld`): uploads that end a pass went from 14,700 to 760 per 10 s.
  Rule: (a) The builders are bound by I16: the draw's submission is set first (`MemoryCore::RecordingSubmission`), and the
  recorder repeats every check. A check made too early costs time, never a wrong picture.
  (b) What a builder does not get, because the pipeline does not exist yet or the memory is busy, is left to the recorder. Until I147 `rc ahead`
  looked a second time.
  (c) `FindPipelineAhead` now runs on many threads at once: they hold `aheadMutex` shared, `Detach` holds it alone.
  (d) The quick answer of the write log, "the GPU wrote nothing here" (`GpuWritten::mayOverlap`), may only err towards "maybe". Pieces of up to
  256 KiB are counted in blocks of 16 KiB, larger ones in regions of 256 KiB, and a question looks at both. A piece leaves the filter with
  the bounds it came with, and new bounds are marked before the old ones go.
  (e) A finished descriptor pool is reset without the lock of the command pools (`ResetCompletedDescriptorPool`): only the recorder fills it,
  and it is finished when the GPU is. `vkResetCommandBuffer` goes through the encoder's ring in order, like the begin after it. Tests: `agc_unified_gpu_owned`, `agc_unified_record_queue`.

- **I66. Changed memory goes to the graphics card as one block, and a compute job spreads it.** No picture fault behind it. The mirror was
  brought up to date by one copy command with a region for every changed piece. A region costs the card 0.4 to 0.75 us whatever its size, and
  Stray had 17,000 of them a frame: 6.4 ms of its 28 ms. Now 0.55 ms; frame 24.5 to 21.5 ms (28 Dec).
  Rule: (a) `UploadScatter` takes pieces of up to 16 KiB whose address and size are whole words. Larger and uneven ones are copied as before,
  between the same two barriers. Without the pipeline or the scratch buffer everything is copied.
  (b) The pieces of a list are spread in no order, so none may name a byte twice. `KeepNewest` leaves every byte to the last piece that names it,
  as the order of the copies did. It has to stay one sweep over the sorted pieces: while Astro Bot loads, tens of thousands overlap, and comparing
  each with each stood still for 80 s.
  (c) The scratch buffer is used again within a list only after a barrier from compute to copy. Between lists the barrier in front of every list
  does that; its source has to hold the compute stage.
  (d) Recording uploads now binds a compute pipeline and pushes constants. Whoever records a dispatch binds its own after the uploads, never before.
  (e) Pages that both sides write are compared with their last known content (`narrowShared`). The changed runs are widened to whole words, since a
  float with one changed byte is one store of the game. Beside bytes that the write log names as written by the GPU they stay exact.
  Counter: `[recode-upload-scatter]`. Tests: `agc_unified_residency`
  (`testScatterDescribesEveryByte`, `testNewestPieceWins`), `agc_unified_gpu_written` (`testSharedPagesSendWholeWords`),
  `agc_driver_unified_upload_scatter` (every byte on the card and the time both ways, needs a GPU).

- **I67. A buffer load knows its descriptor before the shader runs.** No picture fault behind it. The shader worked out stride, bounds mode,
  format and selectors of a buffer descriptor (V#) for every load while it ran, and read a formatted element one component after the other in a
  loop. The vertex program of Stray's heaviest draws did 96 reads one after the other that way, and a skinning job took 114 us whatever its
  size. Now these fields are constants of the pipeline, and a load is one bounds check and one read.
  Rule: (a) `KnownFormat::WordsOf` takes from the V# only what every replay already treats as fixed: stride and swizzle bit, all of word 3, the
  two lowest address bits, and whether an address word is zero (`LoKeyMask`, `HiKeyMask` and the key of word 3 in `ReadLists/Classify.cpp`). Address and
  size stay data. A shortcut that keeps a shader although one of these bits changed makes it read with the wrong layout.
  (b) `snapshotHash` and `preparedBindingPlan` hold the constants (`ResourceSnapshot::knownFormats`), so nothing is shared between two layouts.
  (c) The short load returns exactly what the general one returns. What it cannot know beforehand (a misaligned moving offset, an element that
  reaches past the stride or the end of the buffer) it reports, and one shared helper reads it dword by dword (`load_known_rest`, never
  inlined). The general load stays only for a V# without constants. An element size that is no multiple of four (byte buffers have 1) keeps the
  short load: the shader checks the place it computed, not the element size.
  (d) A V# that is swizzled, adds the lane index, has another type or a reserved selector keeps the general load, and so do buffers the shader
  writes, coherent reads, 16-bit loads (d16), PS4 shaders and fragment modules that are prebuilt without constants.
  (e) A buffer the draw does not read has no V#. It takes the constants last seen for the program (`KnownFormat::Seen`); otherwise every
  combination of switched-off branches would be a variant of its own. An empty V# is the constant zero where its format is used.
  (f) The address of a read lies inside the buffer or is its start, masked to whole words, so a load that fails its checks reads nothing foreign.
  (g) `DropUncalledFunctions` removes helpers that nothing calls once the constants are folded. The bindings of the module are taken before
  that: the recorder decides by them how it serves buffers.
  (h) A constant buffer read at a moving offset (`ScalarLoads`) is one compare with the size the recorder serves, which is never more than the
  size in the V#, and one read of up to four words. Words past the end are zero one by one, as on the console (`load_scalar_partial`).
  (i) Helpers that only read memory the shader never writes are listed in `stableLoads` with their function id. Without that the check for
  waves spread over two subgroups takes their results for different in every lane, and the shader falls back to two lanes for each invocation,
  which doubles its code.
  (j) A mixed-precision multiply-add gets the console's sign of an invalid result only in exact mode, as every other multiply-add already did.
  Length of a shader is also compile time: three pixel shaders of 007 took the driver 40 to 55 s each, during which the game stood still. The
  shorter reads halve that. `[recode-build] draw` in the log names every pipeline that takes longer than a second.
  Switch: `APS5_RECODE_NO_KNOWN_FORMATS=1`. Tests:
  `agc_driver_known_buffer_format` (all 77 formats, plain, typed and constant buffer loads, moving and misaligned offsets, uneven element sizes,
  needs a GPU), `spanned_uniformity`, `agc_spirv_module` (`testUncalledFunctionsAreDropped`).
- **I68. Memory that is written all the time and read by nobody sleeps.** No picture fault behind it. Small GPU buffers often lie in the same
  pages as ordinary program memory. Stray changed about 4,400 such pages in every frame, and four fifths of them had not been read by any draw or
  dispatch for a second. All of them were compared, protected and uploaded at the start of each frame, 7 ms during which nothing else went on,
  and 700 of them took a write fault again. Now an open page falls asleep when it was changed in at least three of the last eight frames and no
  operation read it for 8 to 16 frames: it stays open, listed and dirty, and no collection looks at it.
  Rule: (a) A sleeping page may have changed at any time without a word. So nothing may use its bytes, or decide that they are unchanged, before
  it is awake. `wakeFor` wakes every range in `ResolvedDraw::uses` before a draw or dispatch is recorded, chained draws ask through
  `ConsumeIn`, memory copies and inputs whose own copy was refused through `RouteMemory::WakeFor`. A new way to read the mirror needs one of these three. Small constants and
  inputs that are copied straight from the game's memory need none: the copy is always the current content.
  (b) The change log answers "changed" for a range with a sleeping page (`ChangeLog::sleptIn`), in every question it has. A page that wakes is
  noted while it still counts as asleep; the other way round a lane could ask in between and hear "unchanged".
  (c) Whoever follows the notes, or remembers whole regions instead of asking for a range, has to register its memory first
  (`ChangeLog::Watch`, done by `AppendRegions` and `ChangeFeed::Watch`). Such pages never sleep.
  (d) A question about an open page counts as a read. So memory somebody asks about in every frame stays awake and is followed exactly.
  The exception are questions that only choose between a copy and the mirror ("is this constant clean, or do I copy it?", `constantClean`):
  a wrong "not clean" costs a copy and nothing else. `wakeFor` leaves such ranges asleep as well, but only if every use of exactly this range
  is one that is copied, and no page of it holds GPU results (`copiedIfChanged`); a buffer that has to come from the mirror after all is woken
  there and then (`serveKnownBuffers`).
  (e) Falling asleep takes the busy mark away. The check for newly written memory ignores busy pages because a collection compared them, which
  nobody does for a sleeping one.
  (f) Pages with GPU results, driver stores, or bytes the mirror got ahead never sleep. Since I139 only results on pages that are not marked as shared, and bytes the mirror got ahead.
  (g) A shader that reads through addresses it works out itself (`shaderHasUnattributedBdaAccess`) names no range. The 2 MiB around every
  pointer it is given stay awake for good, except where the pointer is the start of a buffer with a known size.
  (h) Memory under an image or depth record never sleeps (`SurfaceTable::indexSurface` and `DepthRecords` register it). For most readers a
  wrong "changed" only costs time. For an image the GPU drew into it means "the CPU overwrote it", and the drawn picture is dropped. Only such
  records may ask with `RecordChangedSince`, which does not look for sleepers.
  (i) A page that the recorder had to wake stays awake for up to 2,048 frames (since I139 for 128 the first time). Reads of a closed page are not seen, so memory that is written and
  read now and then would otherwise fall asleep again and again and be collected by the recorder each time. Builders wake what an
  operation reads before the recorder gets there (`wakeAhead`); such pages may sleep again as soon as nobody reads them.
  (k) Two changes in eight frames are enough. Astro Bot keeps three sets of per-frame memory, 15 MB each, and rewrites one of them in every
  frame; 3,700 of the 5,300 pages collected per frame lay there, although nearly all of their constants are copied and never read in the mirror.
  (j) The questions stand in front of every draw, so they must cost next to nothing. `SleepFilter` (one bit for each 2 MiB, 512 bytes in all)
  answers first. Without it the searches cost 5.7 ms a frame in Age of Mythology and 1.8 ms in 007, more than the sleeping saved. Where fewer
  than 1,024 pages sleep, all of them wake with a collection that takes them, and nothing sleeps for 2,048 frames. Marking them awake without
  taking them would lose their last changes.
  Report: `[recode-sleeping]`. Tests:
  `agc_unified_page_table` (`testUnreadPagesFallAsleep`, `testSleepingPagesWakeForReads`, `testAskedPagesStayAwake`,
  `testSleepPausesWhereLittleSleeps`, `testReadersNeverMissAWrite`, `testMemoryWrittenEveryThirdFrameFallsAsleep`,
  `testAQuestionAboutACopyIsNoRead`, `testPagesWokenAheadMaySleepAgain` and others), `agc_unified_images` (`testMemoryUnderRecordsStaysAwake`).

- **I69. A row of draws goes on past the end of its pack, and draws that write buffers may follow in it.** No picture fault behind it. Rows
  (I62) used to end with their pack of 16 draws and at every draw that writes a buffer.
  Rule: (a) Every draw of a row brings its own pack (`RunDraw::pack`, `packDraw`). What was asked for the draws of one pack says nothing about
  the next (`PackUse`, by the pack's number).
  (b) A draw that writes follows only if each range it writes is one the setup registered when it opened (`notePackWrites`) and guest memory was
  not allocated or freed since. It ends the row if its place in the order of writes (`barrierEpoch`) differs and the pass already holds writes.
  (c) Draws the lane resolves in full get a pack as well, when they are committed, before their offsets are applied (`DrawPacks::Add` in
  `commitJob`). Tests: `agc_unified_record_queue`
  (`testRunsGoOnIntoTheNextBlock`), `agc_unified_draw_packs`.

- **I70. The lane that decodes never waits for the builders just to keep the order.** No picture fault behind it. In Astro Bot lane 0 stood still
  for 11 of its 25 ms a frame: at every colour metadata and depth expand pass until all draws before it were built, and whenever more than 384
  draws were pending.
  Rule: (a) Such a pass goes through the same queue as the draws, as an entry that is ready at once (`pushBehindBuilds`). The commit thread hands
  entries on in the order of the queue, so it still comes after the draws before it. Nothing may be pushed straight to the recorder while
  entries are pending.
  (b) The limit of pending entries (2,048, `PendingLimit`) only bounds memory. Nothing may depend on how far builders lag behind.
  (c) A job for the builders wakes a sleeping one only if none is watching already (`ProgramBuilderPool`). A watcher that gives up looks at the
  queue once more under the lock, so no job is left lying.

- **I71. What the game only wants to know does not cut the work.** No picture fault behind it. Astro Bot measures itself: about 300 GPU clock
  stamps, 340 interrupts and 640 labels a frame. Each stamp ended the render pass, each interrupt asked for a submit within 250 microseconds,
  and every one of them closed the draw setups: 24 batches a frame.
  Rule: (a) A clock stamp is written into a query pool of its batch inside the open pass (`Recorder::Stamp`). A pool is reset where no pass is
  open: when the batch begins if the last 64 batches had stamps, else the first stamp ends the pass. It is read only when the batch is done.
  (b) Labels, stamps and interrupts behind the same recorded work land together, in the order of the stream (`LabelLandingBatch`). The next
  recorded work begins a new landing (`OpenCompletionTail`), so nothing becomes visible before the work in front of it is done.
  (c) An interrupt with the same number twice in one landing is raised once, at the place of the last. The game's event queue joins events that
  nobody has fetched yet, and every label before it has landed by then.
  (d) An interrupt may ask for an early submit only every 4 milliseconds (`UrgentInterval`). In between it waits like a label.
  (e) A release without a cache action (`Pm4::PlainRelease`) orders nothing: it leaves draw setups open and, with an end-of-pipe event
  (0x28, 0x2f, 0x30), starts no barrier epoch. One with a cache action stays a fence for both.
  In-run switch together with I25 (ee) and (ff): Astro Bot 0.89 ms a frame less (error 0.14), recorder 2.1 ms; 007 0.43 ms (error 0.15). Tests:
  `agc_unified_label_sequence_*`, `agc_driver_unified_draw_storm*` (stamps rise and land before the label behind them, needs a GPU).

- **I72. The recorder does not go to sleep for a lock that is held for microseconds.** No picture fault behind it. Lanes, builders and the
  recorder share the locks of the memory core. They are held for 2 to 20 microseconds, but a thread that finds one taken sleeps in Windows and
  comes back after 35 to 88.
  Rule (`LockTurns`): (a) The recorder tries for up to 200 microseconds before it sleeps, but only on a processor core kept free for it
  (`Waits::MarkOwnCore`). Without one it would take the time from the threads it waits for.
  (b) While it tries, a thread that finds the lock taken as well holds back, for 50 microseconds at most, and then queues as before. So nobody
  waits for ever, also when the recorder comes back again and again.
  (c) Both kinds of waiting count in `Waiting()`: whoever holds a lock for a long list gives it up when somebody waits.
  (d) Only one thread may be marked. In-run switch: 007 0.60 ms a frame less (error 0.18), Astro Bot 0.53 (error 0.27). Test: `agc_shader_memory` (`testTheThreadWithItsOwnCorePresses`).

- **I73. The lane uses the job of a finished draw again only when nobody else holds it.** No picture fault behind it. The lane allocated a
  job and copies of the register banks for every draw.
  Rule: (a) `Recycled` hands an object out only if its own reference is the last one, and reads that count before anything in the object
  (acquire). A builder, the commit thread or the recorder that still needs the job keeps a reference, never a plain pointer.
  (b) Everything that says something about one draw belongs into `JobFacts`, which `Renew` resets as a whole, or into `item` and `state`, which
  are assigned as a whole. A field elsewhere in the job would bring the last draw's value along.
  (c) Up to 4 busy objects are passed over, then a new one is made; a store that is mostly idle shrinks. Test: `agc_unified_replay` (`testRecycledObjects`).

- **I74. A compute job may skip the checks of the job before it only inside one barrier group.** No picture fault behind it; it holds the
  conditions of the short path for compute jobs (`APS5_RECODE_SHORT_DISPATCH`, `recordShortDispatch`). 007 records about
  24,000 compute jobs a second and Astro Bot 9,000, and the usual path took 13 to 17 microseconds for each.
  Rule: (a) The builder lays the job out in a pack like a draw (I53). It must be complete, have one stage, name all it reads and writes, and
  use no image table, no GDS and no workgroup memory buffer. A job whose first of its kind failed one of these stays on the usual path.
  (b) The first job after a pass or other work does what the usual path does before it: images of the pass go
  to their sampling layout, waiting uploads are recorded, the full barrier comes first (`startDispatches`, one function for both paths), and
  nothing asked for before counts any more. While tiling work waits or stores of tables are queued, jobs take the usual path.
  (c) What was asked for reads holds for one submission, batch, queue and barrier group (`openComputeRanges`), because jobs of one group are
  unordered in the game as well. A new group forgets it all, also the copies of constants, and first makes known what the jobs before it wrote.
  Every operation that is neither a draw nor a compute job raises `BreakDispatchChain`.
  (d) Written ranges are asked for each time: no unsaved image or depth plane, no replaced image and no waiting upload may lie over them. After
  the job they are noted as on the usual path (`noteComputeWrites`, `mirrorKnownWrite`), before the next group looks at anything.
  (e) Sampled images follow I25 (l): record current, no clear waiting, sampling layout, no newer write. A job may write images
  if each is a storage record found by its memo and just as current (`directStorage`; such images never leave
  their layout) and no other image memory is written. The records are noted as written right after the job, as on the usual path.
  (f) Pipeline, descriptor set and layout are kept per shader variant, the set for one batch only.
  (g) Any doubt sends the job to the usual path before a command is written.
  Check: `APS5_RECODE_SHORT_DISPATCH=compare:N` builds every N-th job both ways and records it on the usual path; `DIFFERED` in
  `[recode-short-dispatch]` stays 0. Tests: `agc_driver_unified_dispatch_storm*` (rows of jobs that depend on each other, a third of them
  through an image, every result compared with the processor's, needs a GPU), `agc_unified_draw_packs`.

- **I75. A thread that sleeps shows it until it has work.** Symptom (007, 28 Dec, in the check run of a build that was not released): the picture
  stood still 73 seconds into the game, no device loss; the recorder waited for the encoder for ever. Cause: whoever publishes work clears the
  encoder's sign "asleep", so that it is woken only once. A publisher that was interrupted between reading the sign and clearing it came back when
  the encoder had already done that work and slept again. It took away the new sign and woke the encoder for nothing. The encoder looked, found
  nothing and slept on without a sign, and no later work woke it. The clearing had been taken out on 12 December (`e79d5fb248`) for this kind of
  fault, without a rule here, and came back as an optimisation.
  Rule: a thread that sleeps for work uses `Waits::SleepFlag`. It sets the sign again under the lock before every look at the work, so a wake for
  nothing leaves it set. The work is published before the sign is read, both `seq_cst`.
  Tests: `agc_unified_waits` (`testALateWakerLosesNoWake` forces the order, `testNoWakeIsLostUnderLoad`).

- **I76. The texture that was written into the table last has the memory.** Symptom (007, 28 Dec, 20 minutes of play): video memory grew from 12.6 to
  15.1 GB, over the limit of I45, then frames of half a second. Cause: 007 streams textures through one pool of memory and leaves the entries of
  freed textures in its table. We keep an image for every entry, so 9,300 images of 5.6 GB stood for 2.4 GB of the game's memory. The relief of I45
  could take none of them, because the table holds them all, and each was filled again whenever its memory changed.
  A wrongly given up texture is black, so an image goes only when all of this is proven (`SurfaceTable::outdatesLocked`):
  (a) *Order.* Every image knows between which two versions of the table its entry appeared (`Registration`: not yet in `after`, there in `by`). One
  outdates another only if its `after` is no older than the other's `by`. Several programs read the same table through columns of their own and see
  changes late: what they see late has an old `after` and proves nothing. A change that is already known is not counted again (`by > after`).
  Entries that were there when a program first saw the table have no `after` and outdate nothing.
  (b) *Place.* The newer one starts at another address, covers at least half of the older one and is no layer of the same array (`Buries`).
  (c) *Writing.* The memory they share, and the newer one's memory outside of the older one, was written since the older one was registered. A newer one that lies
  wholly inside the older one also has to be new to us: a game that copies an old entry to another place must not blank the texture around it.
  (d) Entries that only moved inside the table, and versions in which more than a sixteenth of the entries changed, register nothing.
  (e) Neither of the two was drawn by the GPU, and at least 100 ms lie between them.
  They are looked at half a second later (`ExamineRegistrations`, 64 a frame), when the new texture's own writes are known. What is outdated goes 2
  seconds later, only from two thirds of the limit on, 8 MiB a frame, 32 when memory is nearly full, and through `evictedHold`, so the GPU is
  done with it. Its entries show the placeholder (I20) until the memory changes in any way, a record is made at the address, or the game
  writes the entry again. What is known about an entry outlives its image (`registrations`), so an image made again is judged the same way. Report: `[recode-image-kinds]`. Test: `agc_unified_images` (`testNewTexturesBuryTheOnesUnderThem`).

- **I77. A quick look-up may not take one page for another.** No picture fault behind it. A page that both the CPU and the GPU write needs care: the CPU's changes are found word
  by word against a copy taken at the write fault, and each fault takes the memory core's lock. Which pages those are was asked of a filter that knew page numbers
  only modulo 4 GiB. A game uses far more memory than that, so most pages looked shared: of 557 write faults a frame in 007 about 470 took the slow way
  for nothing and 10 were on shared pages (28 Dec); Stray had 800 on that way. The game's threads waited 4 to 18 ms a frame for the lock, together.
  Rule: the page table holds one bit for each page (`PageTable::MarkShared`, `SharedPage`), set under the memory core's lock before the range counts as marked, and
  nothing else decides it. A new quick look-up is exact, or it counts its false hits.
  Tried and dropped: taking a mark back once the GPU has left a page alone for 64 frames. The GPU came back to 2,270 of 2,308 pages.
  With it 13 write faults a frame took the slow way in 007, without it 63: about 0.5 ms of waiting, spread over the game's threads.
  Report: the last line of `[recode-frame]`. Test: `agc_unified_page_table` (`testSharedMarksAreExact`).
- **I78. Nothing that runs every frame asks Windows for the run of pages around an address.** Symptom (Age of Mythology, 28 Dec, reported by the user): every frame in which
  the mouse moved took 161 ms instead of 17. Cause: `VirtualQuery` walks to the end of the pages that share the address's attributes. This game's heap is one such run of
  several GiB, which takes about 75 ms. `GuestReadable` and `GuestWritable` were cured of it on 29 November, the two functions that copy to the game were not, and
  `sceMouseReadAbsolutePosition` copies twice.
  Rule: a check of up to eight pages reads their protection with `QueryWorkingSetEx` (about 1 us) and asks `VirtualQuery` only when a page is not resident or not
  writable (`ResidentPagesAllow` in libc's `General.cpp`: `GuestReadable`, `GuestWritable`, `GuestCopyOut`, `GuestCopyOutRows`). A new access check starts there too.
  Tests: `guest_copy_out_rows`, `mouse_absolute`. The time shows only in the game.

- **I79. A texture table that fills the descriptor heap must not leave the next one without places.** Symptom (Age of Mythology, 28 Dec, reported by the user): back in the
  menu after a full match, large parts of the background are black and the game runs at 5 fps (`refs/aom/menu-after-match-20261228.png`). Cause: each of the 28 kinds of
  sampled image had 32,768 slots. The game keeps about 32,700 different views of plain 2D textures in its table all the time. The menu's textures came on top
  while programs of the match still held the match's table. From then on every bind searched all 32,768 slots for a dead owner, found none (0.3 to 1 ms each,
  1,600 a second) and the draw was dropped, with the wrong reason "another shape of a recode record".
  Rule: (a) Plain 2D float textures (`WideSampledKind`) have 131,072 slots as far as the card allows (`WideSlotsWithin`); arrays in the shaders have no
  size, so nothing is compiled anew by us, but the card's driver builds each pipeline once more after such a change.
  (b) A search of a large kind that freed nothing is not repeated for 5 ms.
  (c) A kind with less than a quarter free shows pressure (`SampledPressure`). Then, as when video memory is short, tables no draw used for 30 s are given up
  (`tablesCrowded`). Without that every program of an earlier match keeps its last table, and its images, for good.
  (d) A bind that fails for want of a slot says so. Report: `[recode-resolve]` ("full", "fullest kind"). Test: `agc_unified_heap`
  (`testPlainImagesHaveMoreRoom`, `testAFullTableIsNotSearchedForEveryImage`).

- **I80. Work our core finishes counts for everyone in the driver who waits for it.** No picture fault behind it; found on 28 Dec while merging boykopovar's main. The
  record thread counts finished submissions without the driver's lock. His new wait for a video output that is opened again (`Driver::WaitForVideoOutReopen`)
  read that count, was not known to the record thread as somebody who waits, and walked a table (`reopenExemptions`) the record thread erases from.
  Rule: (a) In our build `completed` and `idleWaiters` are atomic. Whoever waits for finished work raises `idleWaiters`; the record thread
  wakes everybody counted there (`Driver::completeRouted`). (b) `completedOutOfOrder` and `reopenExemptions` are read and changed only under
  `completedMutex`. (c) A submission our core takes is entered in `reopenExemptions` like any other. (d) After every merge look at each new use of these four names.
- **I81. The driver's own limits on work ahead do not hold for our core.** No picture fault behind it. His driver makes the game wait while 12 graphics or 36 submissions in all
  are unfinished, and after a dropped picture submits and waits for the open work. Our core paces itself by the flips, a submission counts as unfinished until
  it is recorded, and a flip is only shown once its work is done, so both would only slow the game's thread down.
  Rule: `waitForSubmissionRoom` returns at once while the record loop runs, and `Driver::Present` does not wait for work when flips follow theirs
  (`Releases::FlipsFollowWork`).
- **I82. Shared files show boykopovar's text without the switch.** (user, 28 Dec.) A change of ours in a file he also has is one of three kinds. It helps both cores: it stays, for both. Only our
  core uses it: it goes into `Unified/`, or behind `#if ANYPS5_UNIFIED` where it has to be in his file. It served the old drawing path only: it goes.
  `tests` of ours live in `Unified/tests`, shaders in `Unified/shaders`; his `CMakeLists.txt` has three lines of ours. Shaders have no switch, so a changed
  shader of his is copied (`TextureDetile.comp`, `DispatchArguments.comp`). `PerformanceOverlay` is a copy as well.
  After a merge read what he changed in the `#else` halves: those changes do not reach our half by themselves.
- **I83. A barrier names every shader stage the device runs.** No picture fault proven behind it; found on 28 Dec while checking the merge. Eleven stage lists of our core
  were written out by hand as vertex, fragment and compute. Tessellation and mesh shaders were missing in most of them: the image tables, constants written back from
  images, cleared metadata, argument copies. A mesh shader does not come after the vertex stage, so it could start before such a write had landed; a tessellation shader waits, but the write need not
  be visible to it. The barrier at the end of a pass left out mesh shaders and still claimed to cover everything.
  Rule: `GuestShaderStages(context)` (`ShaderStages.hpp`) wherever shaders of the game are meant, `ALL_GRAPHICS` at the end of a pass. A single stage by hand only
  for our own passes, whose shaders are known (`HtileClears`, `MetadataClears`). Test: `agc_unified_shader_stages_tests`.
- **I84. A flush inside a section that holds the GPU mutex takes it once more.** No picture fault behind it; boykopovar's test `agc_draw_index_flush` found it on 28 Dec. Taking the GPU mutex takes the
  record mutex too, and the flush hook (`flushForAccess`) skipped its own lock whenever the record mutex was held. Called with the GPU mutex held, its wait saw a depth of one, took itself for
  the outermost holder and gave the caller's mutex away for the time of the wait.
  Rule: the hook goes without the lock only on a thread that holds the record mutex alone.
- **I85. Shared memory our compiler adds has to fit the device.** No picture fault behind it; boykopovar's test `agc_lds_lock_budget` found it on 28 Dec. A wave of 64 spread over 64 threads hands
  values between its lanes through shared memory. Ours writes two halves in turn, which saves a barrier and takes 512 bytes instead of 256, but the check whether a shader's shared memory fits the
  device (`SpannedWaveWorkgroupBytes`) only knew the 256.
  Rule: `spannedExchangeDoubles` is on only with 1.5 KiB to spare. Anything else we add to a workgroup's memory needs the same check.
- **I86. The record thread never waits for its own open batch.** No picture fault proven behind it; our test `agc_driver_unified_memory_copy` found it on 28 Dec, in the version
  pushed that afternoon as well. A wait the label table had already answered still read the label from guest memory, only for the wait history. With the label on a page the open
  batch writes, that read faulted and waited for the batch, which only the record thread itself could have sent: 15 s of standstill, then a crash.
  Rule: a passed wait notes the table's value. A wait on a page an unfinished batch writes asks for that batch and parks (`MemoryCore::WriterAwaited`). A read fault that gets
  no answer from the loop for 2 ms sends the batch itself if the record mutex is free (`MirrorHost.cpp`, `submitForLoop`). Reports read guest memory through `guestValue` only.
- **I87. A page the graphics card owns keeps the note of what was written there until it lands.** Found by the same test: a copied buffer held the shader's word where a label had been
  stored after it. The short path for compute jobs may note a job's writes and then step back, and the usual path notes them again; two jobs of one batch writing the same fresh buffer do the
  same. The first note leaves the pages open, the second takes them over, and the landing of the first removed the notes of all of them. A label stored on such a page was
  replaced by the older page from the mirror at the next read.
  Rule: the landing of open pages leaves owned pages alone (`takeOpenPieces`), and `FlushGpuWrites` lands an owned page even without a note, because every store of the driver relies on it.
- **I88. A finished batch is not yet a landed batch.** Same test, new case "a buffer behind a wait on a word a shader wrote". A page written in part lands a moment after its batch, on the
  host copy thread. Copies, conditions and GDS transfers on the record thread only asked whether the batch was finished and read the old bytes in between.
  Rule: before the record thread reads guest memory the graphics card writes, `awaitLandings` (`MemoryCore::LandsLater`).
- **I89. A load behind the wait for stores sees the stores of the whole wave.** Found by boykopovar's test `agc_driver_wave_store_load`. Our compiler lets the lanes of a wave of 64 run on
  their own when nothing ties them together; a store, `s_waitcnt_vscnt` and a load were not counted as such a tie.
  Rule: `LoadsWaveStores`; a group barrier behind the wait orders the lanes already, so such programs keep their speed. Test: `agc_wave_lanes`.
- **I90. Short forms of the compiler follow the bounds of the general form.** Found by `agc_driver_known_buffer_format`, which did not compile after the merge and so stayed silent. boykopovar's
  `887fda04d9` made a structured buffer check the whole element (`offset + size <= stride`); our loads with a known format still checked its start.
  Rule: a change of the bounds in `SpirvRuntimeBuffer.cpp` is made in `SpirvKnownFormat.cpp` too. After a merge every test program has to build before its results count.
- **I91. What only our core needs does not run in his.** Three of his tests failed on his own core in our tree on 28 Dec, all through changes of ours in shared files: driver stores booked
  without a lock, which his check for host imports could not see; large memory blocks that were not looked at again after three clean walks; copies onto pages his rule refuses.
  Rule: his core gets his text back. The first is on with `ANYPS5_UNIFIED` only and tied to his check there (`BeginPointerImport`), the second is gone, the third is behind the switch.
  Compare a failing test with his untouched code first (`scripts/mergesuite.sh upstream`).
  A changed line in a file both cores use stands in `#if ANYPS5_UNIFIED`, with his line in the `#else`, also when it looks harmless for both (29 Dec: image steps in `PassHazards`, `RecordMeshArguments`,
  the flip a title waits for). `work/clean/hislines.py` compares the original core's view of every shared file with his text; it says "0 files lose lines of his" before a push.
- **I92. A block the lanes of a wave enter on their own gets no lane exchange, whoever plans it.** Found on 28 Dec after the merge: 21 of 594 saved shaders, the largest ones of 007 among them,
  fell back to two lanes per invocation (up to 1.7 times the size), because an exchange sat in a branch the lanes take differently. boykopovar's `fbf697f292` makes scalar branches uniform with
  an exchange when a barrier hangs on them, and took every wave-mask branch for a barrier, also the ones `LaneRegions` had freed. The barrier of a wait for stores (`835d6c6418`) was not known to `LaneRegions` either.
  Rule: `independentRegionBlocks` names the blocks that run lane by lane and a planner that adds exchanges skips them; an instruction that brings a barrier is listed in `needsWholeWave` and
  decided before `PlanIndependentSelectionBranches`. After a merge translate the saved shaders with both compilers (`scripts/lanemodes.sh`): no shader with one wave in its group may run two lanes per invocation. Test: `agc_wave_lanes`.
- **I93. The level count of a 3D texture is asked in a function of its own that nobody inlines.** 28 Dec, after the merge: 007 died 13 to 52 seconds into every start with an access violation in
  NVIDIA's shader compiler (617.42, `nvgpucomp64.dll+0x6b5fb6`) while it built a small volume shader. That compiler crashes on `OpImageQueryLevels` of a 3D image in the body of a loop: 61 combinations
  tried, only 3D, only inside the loop, also through a function it inlines, never with `DontInline`. boykopovar's `65060ba22f` asks for the count at every sample of a 3D texture, inside a function
  kept apart; our `HelperMerges` cleared that mark for speed and so put it into the loop. His core alone builds the same shader.
  Rule: `SpecializeSpirv` drops image queries nobody uses and, in a module with a loop, moves the ones that are left for 3D images into a small `DontInline` function (`isolateVolumeLevelQueries`).
  Whoever clears `DontInline` marks (`HelperMerges`, `allowInliningSmallHelpers`) leaves that function alone. Tests: `agc_volume_levels`, `agc_unified_helper_merges`.
- **I94. A crash report names the shaders being built.** It took four runs to find the shader of I93. `BuildNote` keeps thread and module of every pipeline build of our core in the note of the crash
  report. New code that builds pipelines puts a `BuildNote` around it. Test: `agc_unified_build_notes`.
- **I95. A Vulkan command the recorder gives in every frame is put into the encoder's queue.** A command the encoder does not carry over makes the record thread wait until the encoder is empty. After
  the merge boykopovar's `41c0bbdc33` sets the depth bias with `vkCmdSetDepthBias2EXT`: 30 such stops a frame in 007 and Astro Bot, 6 ms of the record thread.
  Rule: a new command in the draw or dispatch path gets a `CUSTOM` or `VALUE` entry in `CommandEncoder.cpp`, never `LOCKED`. The line `[recode-encoder]` names the command that stopped the record thread most;
  more than one or two a frame is a fault. Test: `agc_unified_command_encoder`.
- **I96. Text the game passes in every frame is read without a Windows call.** `1d13d36253` made the marker calls of `libSceAgc` read their text with a check, up to 2 KB through `ReadProcessMemory`,
  0.9 ms a frame of 007's render thread. The texts lie in the game's own program image, where the guarded copy is as safe.
  Rule: `CopyGuestBytes` uses the guarded copy for the program image (`InProgramImage`) as for the stack and the arena. Test: `guest_copy_guest_string`.
- **I97. A shader pays for exactness only where it can be seen.** The merge of 28 Dec added three things to our shaders: every point sample asked for the size and the level count of its image and chose the
  texel with 64-bit arithmetic (`f1e4908120`), every sampled value and every 16-bit result was checked for the bits of an invalid number (`d3d745007f`, `494a25c8d6`), and so was every interpolated value
  (`b040573ae8`, `f6a487a00d`). 007: 16.4 to 18.9 ms of GPU work a frame in the same scene, all of it in about 14 compute shaders, the largest (`46bc8ad8`) 1.07 to 1.75 ms.
  The texel choice stays: the RTX 5080 cuts a coordinate off where the console rounds it to 1/256, and at a texel edge (every half resolution pass) 67 % of the samples read another texel (`work/slower/pointprobe`).
  Rule: the bits of invalid numbers are kept only with `ExactF32Arithmetic()` (his core), for 16-bit numbers as for 32-bit ones. A point sample asks once, for the size; `PointSampleSnapNear` gives the console's
  texel with 32-bit arithmetic, `PointRoundCoordBaseLevel` says when the level is known to be the first. Test: `agc_driver_unified_point_sample_texels` (his strict test on our path). The cost of the
  saved shaders is part of `scripts/aftermerge.sh`.

- **I98. One image layout where the card says it costs nothing, and what the layout changes did besides.** No picture fault stands behind this one. Astro Bot's flight began 189 passes a frame; 50 of
  them only because draws read and wrote the depth image of their pass in turn, with no wait of the game in between. Every new pass also drops the open draw setups (I25).
  (a) `Context::oneImageLayout` is on when the card has `VK_KHR_unified_image_layouts` with `unifiedImageLayouts` and our core is on (`APS5_RECODE_ONE_LAYOUT=0` turns it off). Colour and depth images then
  stay in `VK_IMAGE_LAYOUT_GENERAL` (`VulkanSurface::OptimalLayout`, `DepthRecord::Settled`); only copies of depth images still change to a transfer layout and back. Every other card keeps a layout for each use.
  (b) A change of layout was also the barrier between drawing an image and reading it. So a pass with a target in the general layout is fenced (`PassInputs::fenced`): it ends with the full barrier and is never
  joined with the next one. That holds on every card: before, a pass without depth whose first draw did not read the target of the pass before it left the barrier out and forgot that target.
  (c) `PassDepth` holds the step (I47) in which the pass first read and first wrote its depth image. A draw that reads what an earlier step wrote, or writes what an earlier step read, begins a new pass. Within one
  step nothing is ordered: a pixel gets the old or the new depth, on the console too.
  (d) The short path asks the same question: `directDepthFits` when a setup is opened, `shareDepth` for every draw, and a row of draws ends at a new step once the pass has read its depth.
  Tests: `agc_driver_unified_depth_steps` (write then read, read then write, both in one step; 256 draws take 256, 256 and 2 passes) and the same with a layout for each use (`_layouts`).
- **I99. Arguments of indirect mesh draws are converted a group at a time, before the pass begins.** A mesh draw whose arguments the card wrote needs a small compute job that turns them into group counts. Each
  of them ended the pass (14 a frame in Astro Bot). `PrepatchIndirectArguments` now does it for all such draws among the next ones of the pass, with one barrier before and one after the group. Conditions as for
  ordinary indirect draws: same submission and targets, nothing but draws in between, none of them writes anything but its targets, the arguments are clean in the mirror. A strip that restarts stays on the
  old way, its table lies behind the arguments. Test: `agc_driver_recode_indirect_arguments` (`testMeshArgumentGroup`).
- **I100. A pass begins on its own, and its first draw takes the short path.** No picture fault stands behind this one. The first draw of a pass took the full path, 45 us against 6 for a draw that opens a setup,
  though beginning the pass itself costs less than 1 us.
  (a) `startPass` (`DrawRecorder/PassStarts.cpp`) is tried once when the short path found no pass that fits (`passSolves`), and only where the full path would begin a new pass too (`passWish`): none is open,
  the targets differ, or the draw reads across a wait what the pass wrote (I47, I98). If the key of the open pass turns out to be the same, the pass goes on. A pass that can go on is never ended for this.
  (b) Whatever needs commands outside a pass comes before it, as on the full path: saved image content under the draw's inputs, readers of images as buffers, image tables, images still to be converted, the
  targets (only those `crossPassTargetsFromCache` knows), waiting uploads.
  (c) The full path keeps a draw whose images are not ready, that writes anything but its targets, whose target has a clear of its compression data waiting, or whose target or compression data a queued store
  touches; and every draw on a card without the one image layout (I98), because a change of layout would belong here too.
  (d) Both paths prepare the targets and order the pass with the same functions (`settleTargets`, `orderPass`). If the short path then refuses the draw after all, the full path goes on in the open pass.
  Tests: `agc_driver_unified_pass_starts` (256 draws that take turns between two images and read each other: 254 of 256 passes begin on their own), the same compared with the full path (`_compared`: as many
  passes, so the full path accepts every one) and without it (`_usual`).

- **I101. A batch that is due waits for the end of the open pass, but never without a limit.** No picture fault behind it: a batch submitted inside a pass cuts the pass in two, and the setups kept open
  in it are lost (I25). An interrupt the title waits for goes out after 0.25 ms between passes and after 2 ms inside one, a label after 3 and 8 ms, a full batch at 2,048 pieces of work and at 3,072 inside a pass.
  The limits stay: threads of the title sleep until these arrive. `[recode-loop]` counts why batches went out and how many of them cut a pass.
- **I102. A compute job or draw whose inputs are not ready gets them ready and then asks again from the start.** No picture fault behind it. The short path (I25, I70) used to hand such work to the full path: images still to be
  bound or converted, write-backs under its reads, uploads, targets never seen, arguments to convert.
  Rule: (a) What it takes to get ready is done outside a pass and by the functions the full path uses. After that every question is asked again; nothing decided before counts any more.
  (b) There is a fixed number of rounds. Work that is still not ready goes the full way.
  (c) A pending write-back only counts when the work reads its bytes. The page alone is not enough to leave the short path, and never enough to call the bytes current.
  (d) A pass that was closed only by a label or a wait between two steps may be taken up again when its key (views, size, layers, samples) is the draw's own; targets and depth are asked as for a new pass (I98).
  Not when a clear of metadata is known that `promoteTargets` has not seen for these targets (`targetsSettled`).
  (e) The retry leaves the record of the pass first: a setup that points into it would outlive it.
  (f) An image that only lies over a target keeps its form. The self-check of 007 on 29 December found about 1 of 10,000 draws of one program where the usual path ended the pass and the short path drew on. The
  short path was right: while a clear waited anywhere, `promoteTargets` gave every image over the target the target's format, also older ones of another size whose memory the target had taken over, a new image,
  a copy and a new pass for nothing. Now only the image that holds the target (`Images::HoldsImage`) changes its format there; one that a draw reads while it draws over it, or whose own clear waits, is changed
  as before. Test: `agc_unified_images` (`testImagesOverATarget`).
  Tests: `agc_driver_unified_pass_starts` (targets never seen, a pass taken up again behind a label store, two targets in turn with labels between the draws, an image read through a description never seen).
- **I103. Rows of draws that only differ in their data are written by the encoder thread.** No picture fault behind it. In Astro Bot 3,000 of 5,200 draws a frame differ from the draw before them only in constants, push words and
  offsets. The recorder now asks about such a row once and hands it over (`DrawRecorder/EncodedBlocks.cpp`); `EncodedDraws::Expander` fills in the data and gives the Vulkan calls.
  Rule: (a) A builder says that a draw follows (`DrawPacks::NoteCall`), and only when pipeline, sets, dynamic states and the shape of its data equal those of the draw before. A new kind of state a draw can set has to join
  that comparison.
  (b) The memory of the whole row is checked before the row is sent, by the same questions as for a draw of its own (I62). A page that changed ends the row before its draw.
  (c) The encoder thread reads the pack, which nobody changes any more and which the message holds, and the tables sent to it. It never looks at the recorder's state.
  (d) Room in the ring for constants is reserved by the recorder in one piece for the row; the row ends when there is none.
  (e) Order comes from the encoder's queue alone (I95): between `BeginWork` and `EndWork` the recorder sends nothing else.
  `APS5_RECODE_ENCODED_DRAWS=compare` lets the recorder write the draws and compares what the encoder thread would have written: 6.2 million draws of Astro Bot and 007 without a difference.
  Tests: `agc_unified_draw_packs` (`testCalls`, `testBlocks`), `agc_unified_command_encoder`, `agc_driver_unified_draw_runs` as it is, `_encoded_compare` and `_encoded_0`.
- **I104. A remembered draw is found by the words that decide, not by trying.** No picture fault behind it. A key held 32 plans, tried one after the other. Astro Bot draws hundreds of meshes with one state, each with its own vertex
  format and textures: the plans pushed each other out, 330 draws a frame were built from scratch and 9,000 plans a frame were tried in vain. Mesh draws had no plan at all. Built from scratch a draw costs a builder about 45 us and
  the committing thread 15; that was 9 of its 20 ms a frame.
  Rule: (a) `Plans::Choose` hashes what `Replay` compares from registers and vertex formats: the masked user words of the read lists, the vertex format of each stage, the compared registers, the low bits of target
  addresses. `Select` computes the same from the draw. A new check of this kind in `Replay` has to join both, otherwise plans that differ in it pile up under one hash and push each other out again (32 a hash, 1,024 a key).
  (b) The hash only chooses. `Replay` still checks everything, so a wrong choice costs time and never a wrong picture.
  (c) The index buffer of a mesh draw is four of its user words (`MeshIndexWords`), and a tessellated draw with instances compiles for the patches of an instance (`InstancePatches`): both paths use the same
  function. The second half of a merged shader starts with eight words of its own, the pointer first (`StageSource::mergedPointer`).
  (d) A stage answered from the memo of captures brought no read list, so its draw was refused a plan again and again. After two hits the full path is taken once to learn the list, at most every 60 frames.
  Checked by building draws both ways: 71,263 mesh draws of one 10 s stretch of Astro Bot equal.
  Tests: `agc_unified_replay` (`testChoice`, `testMergedUserWords`, `testInstancePatches`, `testEviction`).
- **I105. Changed memory of a waiting submission may be collected by a helper, but the ticket decides.** `rc consume` (`ConsumeAhead`) collects it while the lane still decodes the submission before (`Front::Behind`).
  Rule: the lane still covers the ticket of every submission before its first operation (`ConsumeTickets::Cover`), whether the helper came first or not, and a pass that was already running when the ticket was drawn does not count.
  `APS5_RECODE_CONSUME_AHEAD=0` leaves it to the lane. Test: `agc_unified_consume_publishes`.
- **I106. A builder never waits for the lock of the memory core.** No picture fault behind it. The builders look at the memory of the draws they made; eight of them stood in line for one lock, and the record
  thread stood behind them, 1.3 of its 21 ms a frame in Astro Bot.
  Rule: whoever only looks ahead tries the lock (`RouteMemory::TryConsumeIn`). If it is taken, the memory is left to the recorder. The record thread itself always waits: its look is the
  one that counts.
- **I107. The lane copies no shader registers.** No picture fault behind it. Every draw took a copy of 1 KB of registers along, 2.5 of the lane's 18 ms a frame, for the few that are worked out anew.
  (a) A job holds the words that differ from draw to draw (its patch) and a shared copy of the registers with the same contents beside them, found by that content (`SharedBases`, `StructKeys::DrawShaderBase`).
  `BuiltDrawJob::Shader()` puts both together for whoever needs whole registers. A patch that hit the limit of the key takes a full copy as before.
  (b) A remembered draw reads the user words of a stage from the patch, at the place learned with it (`Plans::LearnUserWords`). Only if every word is there in one piece (`wordsKnown`); otherwise it asks for the
  registers (`Plans::ReadsRegisters`).
  Test: `agc_unified_replay` (`testWordsFromPatch`).
- **I108. A pass without a target is a pass like any other.** No picture fault behind it. Astro Bot draws about 50 times a frame only to write buffers. Their pass was never remembered, so each took the usual
  path, 23 us instead of 4.
  Rule: `rememberRecordTargets` keeps an empty list too. A draw that writes buffers may begin a pass on its own when its writes are registered (I25), its step is known (I47) and no store waits for that memory; the
  barrier in front then covers shader writes whatever the command before it covered. Test: `agc_driver_unified_pass_starts` (three rounds of writes to the same words, a wait of the game between them).
- **I109. Operations travel as pointers.** No picture fault behind it. An operation is 640 bytes; it was copied into the job, out of the job and into a queue that asked for memory every time.
  Rule: items come from `Loop::NewItem` and go back through `Loop::RetireItems`, which lets go of everything they hold. After `Push` the job has no item any more. The committing thread takes up to 16 finished
  jobs at once and hands them over in one go; `inFlightQueueCounts` falls only after that, and whoever wants to go behind the builds asks for this count, not for the jobs still waiting. An operation that was
  worked out anew never holds back the finished ones before it. Once a builder has marked a job done it belongs to the committing thread: what the builder still needs of it, it takes before (29 Dec: Astro Bot
  stopped in `rc builder` 126 s into a run, reading the queue number of a job whose item was already gone). Test: `agc_unified_record_queue`.
- **I110. What the record thread will ask about is fetched before it asks.** The draws of a pack are asked about together, from lists a builder on another core wrote; 5,300 draws a frame, 7 us a question.
  `RecordQueue::LookAhead` names the pack that begins four operations ahead (its head) and two ahead (its lists), `Touches::Prefetch` fetches them. The label table keeps the last four stores of a word in one
  cache line instead of a list of nodes; states with the same targets, extent and samples carry the same number (`DrawChain::PassShapeOf`), so a setup is placed in a pass without comparing them. A depth image
  waits only for the memory of its tile data, not for every copy in flight.
- **I111. A vertex buffer is not held against unsaved images, on no path.** No picture fault behind it. Astro Bot binds vertex buffers of 64 MiB; small images that are not saved lie inside, and about 100 packs a frame
  fell back to a check for every single draw. The usual path saves images for what a shader reads as a buffer (`uses` before `imageBegin`), never for vertex buffers, so the short path has no reason to.
  Rule: in a pack a vertex buffer has a span of its own (`InputSpan::vertex`), never joined with indices or read by another kind. One with unsaved images inside is remembered in `chainVertices`, not in the checked
  ranges: a constant or an index at the same place is still asked about. Write-backs that wait (`pendingGhosts`) count for vertex buffers as before, and a write into one drops it. Test: `agc_unified_draw_packs`.
- **I112. A small write of the game's own threads asks cheaply first.** No picture fault behind it. Whatever our library writes for the game (command packets, register lists on the caller's stack) first settles
  what the card may still write there. Astro Bot makes 13,500 such writes a frame, 95 % of them to the caller's own stack, 0.33 us each, 15 of the 23 ms its four drawing threads use; every one tried to take the
  record thread's lock.
  Rule: an answer that is nearly always "nothing" is found without a lock and without a shared counter. `flushLinearTarget` asks `Images::LinearTargetsDrawn` first; a thread keeps the list of pending writes and
  the gap around the last address until the list changes (`ThreadSnapshotOverlaps`, `publishGeneration`); variables of a thread on this path are `ThreadVariable`, the runtime's own cost a call and a lookup each.
  The order stays: a write into a range the card still writes waits as before. Tests: `agc_unified_host_writes`, `guest_arena*`.

- **I113. Occlusion counters are added up side by side only while no two dumps share a slot.** No picture fault behind it. Stray asks about 1,050 boxes a frame; every question dumps the counter twice, and the driver writes
  each dump to the mirror and to the memory it lands from. One GPU thread walked all segments and dumps three times, reading its list over the bus: 8.65 of 18.7 ms of the card a frame, in front of the results the game waits for.
  Rule: (a) `SampleFold` turns the segments into running totals in one job (64 invocations, carries kept in two words) and then writes the dumps in three jobs, 64 to a group. The three steps stay: upper half without the ready bit,
  lower half, upper half with it, with a barrier between them, because the processor may read a slot at any time.
  (b) Side by side means that the order of the dumps is lost. So the targets of a run are compared first (`SampleFold::SlotsApart`): a slot is 8 bytes every 16, two dumps 8 bytes apart lie between each other's slots, everything
  else within 248 bytes shares one. Then the old shader adds them up one after the other, and the last dump wins as before.
  (c) The total before the run is kept in the third and fourth word of the counter buffer, for dumps with no segment before them. Nothing else may use those words.
  `APS5_RECODE_SAMPLE_FOLD=0` brings the old way back. Tests: `agc_unified_sample_fold`, `agc_driver_unified_sample_folds`, `agc_sample_dumps`.

- **I114. What a batch gives back to the game lands from one ordered list.** A lone occlusion dump used to write zeros between its counter words, so the counters of the other half of a query lost their ready bit; Stray does
  not look at them. Before, each label, each wide store and each dump of a batch was a completion of its own, about 4,180 a frame in Stray, and each store went through the whole driver path: 7 ms a frame on the write-back
  thread, with the game waiting for the last of them.
  Rule: (a) `LandingList` keeps labels, wide stores, dumps, clock stamps and interrupts of a queue in stream order and lands them front to back after the batch. A list goes on only while no other completion was added behind it
  (`Recorder::OpenCompletionTail`), so everything else that lands with a batch keeps its place. The list is asked for after the dump was recorded, never before: recording a dump may open a new batch.
  (b) A list opened by a dump sets no deadline. The first label that joins it must call `NoteJoinedLabel`, an interrupt also `NoteUrgent`, or the batch is sent too late. Dumps count as landings under way from the moment they are recorded.
  (c) Stores that lie on touching pages go to memory together (`GuestMemory::WriteTogether`). What is noted for them are the exact bytes, never the gap between two stores: a noted gap would pass off a write of the game as our own.
  An interrupt ends such a window; one that cannot be written is written piece by piece, so a bad address loses only itself.
  (d) A dump writes the 8 bytes of each block of the counter and nothing between them (`LandingBytes`).
  (e) A landing slot is used again only after it landed (`SampleSlots::landed`); with more dumps under way the buffer doubles.
  Tests: `agc_unified_landing_bytes`, `agc_unified_label_sequence`, `agc_driver_unified_query_rows`, `agc_driver_finisher_label_order`.

- **I115. A row of draws goes on over small stores.** No picture fault behind it. An occlusion query of Stray is a cleared slot, a dump, a box, a dump, a flag and a marker. Each was a step of its own on the record thread and cut the
  lane's batch of draws, so 1,050 boxes a frame were built, checked and recorded one by one: 13.4 ms on the way the game waits for.
  Rule: (a) markers, dumps and label stores that carry no flip stay in the lane's batch of draws (`StaysAmongDraws`). Everything else still ends it.
  (b) On the record thread a row passes them only if they belong to the same submission, stand under no condition and raise no interrupt (`RecordQueue::StaysInRow`). They are recorded in their place, between the draws.
  (c) Before a store is recorded its bytes are held against everything the row has checked (`storePasses`, the rules of `StorePassesChains`). A store into memory the draws read, into an image or into a written buffer ends all open
  setups, as it did when it stood alone. A block that is left to the encoder thread never reaches over a store.
  (d) A row that ends at a draw has already recorded the stores in front of it: `Row::Leave` skips them, or they would be recorded twice. Sending the batch waits until the row has ended.
  (e) 512 counted stretches to a pool, 4,096 stretches and 8,192 dumps to a run: a full pool or run ends the pass in the middle of a row.
  Tests: `agc_driver_unified_query_rows` (also with `APS5_RECODE_DRAW_CHAIN=compare`), `agc_unified_record_queue`, `agc_driver_unified_draw_dumps`.

- **I116. A block of draws gets one check over all its new memory.** Found by the draw storm test before any game ran with it. Each block of 16 draws asked about 50 ranges one by one, 0.6 us each, 5.4 ms a frame on Stray's record
  thread. Keeping the answers over a new pass brings nothing (switch test of 29 Dec, +0.04 ms, error 0.12): blocks mostly read memory no block before them read.
  Rule: (a) `askBlock` takes what the block has not asked yet (from the runs of I120), looks up its places in the mirror and then holds the whole list against what is open: pass targets, ghosts, unsaved images, collections under way, copies not
  recorded yet, queued stores. If anything in it is open, nothing is kept and the block takes the old check range by range, which knows what to do.
  (b) The places come before the question about open copies: looking up a range for the first time queues the copy that fills it.
  (c) The lists `packSpans`, `packCopies` and `packConstants` are what `sendPlaces` gives to the encoder thread. Every way through the check must fill them, or a block draws with the places of the block before it.
  (d) Whether an input lies in memory mapped twice is found out by the builder (`InputSpan::aliased`). It holds as long as the block does: every change of the mappings raises the allocation number a block is bound to.
  `APS5_RECODE_BLOCK_CHECKS=0` brings the old way back. Tests: `agc_driver_unified_draw_storm*`, `agc_driver_unified_block_checks*`, `agc_driver_unified_draw_runs*`.

- **I117. A block of draws outlives a change of the memory map that does not touch it.** Stray maps memory while it loads and streams. Every such change raised the allocation number, and every block built before it was thrown away: 73,659 draws in 10 s
  took the slow way and ended the rows of 45,175 of them.
  Rule: a block with an older allocation number is kept when the list of changes since then is known, none of them touches a range of the block (inputs, reads, copied pages, constants, writes, up to its last finished draw), and none
  of its inputs lies in memory that is mapped twice by now: a second mapping changes that answer without touching the block's own addresses, so it is asked again. An unknown list means the old way. A refusal is not remembered, because more draws may be ready later.
  Counter: "blocks kept over a change of the memory map elsewhere". Test: `agc_unified_draw_packs` (`testMapChanges`).

- **I118. A draw without a plan is finished on the builder that built it.** `rc commit` resolved every such draw by itself, one after another: descriptors, table maps, the plan, the pack, the look ahead for the recorder. In the cutscene of 007 that were 1,330 draws a frame
  at 22 us, because draws with image tables take no plan (`learnPlan`, "image tables"; comparing the table memory was tried on 11 Dec and missed too often). The thread was full (30.3 of 32.9 ms), the recorder waited for it and eight builders were idle for two thirds of the time.
  Rule: (a) `finishJob` runs on the builder right after the build. What it needs for itself, counts, lists and the memo of layouts, belongs to the thread (`Finishing`); the report adds the threads up.
  (b) The lock `mutex` covers the refill of descriptors, the table maps, the rectangle shaders and the generated barycentric stages, nothing else, and their pointers are read only under it: a change of the device takes them away.
  (c) The handover (I147) goes in order and does for every draw what a replayed draw needs there (`finishReplayed`). Whatever is added to it is paid by one thread for all draws of a queue.
  (d) Versions of a table map are no longer made in the order of the game. Each version is complete in itself; the list of changes against its predecessor only saves time.
  (e) A batch goes into one pack, replayed and built draws alike, so the recorder sees fewer and longer blocks.
  Result, 007 cutscene: 32.9 to 26.4 ms a frame, 1 % worst 88 to 44 ms, `rc commit` 30.3 to 6.6 ms. The memo of finished stages is gone: it answered 2 % of the stages. Tests: `agc_driver_image_table*`, `agc_driver_bindless*`, `agc_driver_heap_device_replacement`, `agc_driver_unified_*`.

- **I119. Only a hand-over by the game makes the memory checks of submitted work start over.** I16 lets a draw skip a page the game wrote after the draw's submission. The end of every frame, every recorded flip, a parked pipeline and a step every 8 ms took that
  away from everything under way: each page written since was taken again by the record thread, uploaded in the middle of a pass, and the draw left its row. None of these four hands anything over: the memory of a submission is collected before its first operation is recorded.
  Rule: the floor of a queue rises with a wait on a label that guest memory answered (I123) and with a signal of later work (I122), nothing else. The other four only count the check number on (`BumpCheckEpoch`). A new way for the game to hand data to work already submitted has to raise the floor.
  What it changes: a game that writes into memory of submitted work without any wait is seen by its next submission, no longer within 8 ms.
  Stray, switched inside one run: 0.48 ms a frame less (error 0.10), record thread 0.81 ms less (error 0.09); rows of draws ended by their pack fall to about a fifth.

- **I120. The builder lists the memory a block of draws asks about.** No picture fault behind it. I116 gave a block one check, but the record thread still collected the 25 ranges of a block from four lists, one by one, and remembered each of them: 5.1 ms a frame in Stray, 4.0 in
  Astro Bot, 3.2 in 007, its largest part in all three. Skipping the questions as a test took 6.1 ms from that thread, so the asking had to become cheap.
  Rule: (a) `Writer::addRuns` lists the new memory of every draw as page runs, neighbours of one kind joined, and marks what has to be asked: `reads` (unsaved images count), `settles` (has to be in the mirror), `decodes` (has to be mapped). A new kind of memory in a pack belongs into the runs,
  or nobody asks about it. Runs of a draw that is ready never change.
  (b) The recorder asks for the runs up to the last draw of the block. In a new scope it starts from the first run, also when the block starts in the middle of the pack: a later draw may use memory an earlier one listed.
  (c) An input of up to 64 KiB in memory the game still writes is copied from the game's memory; larger inputs and pages read by address are taken by the check itself (`blockChanged`), except where the GPU has results. A finished collection does not mean that every page is settled:
  busy pages are compared once a frame, and later collections of that frame leave them (`Fate::LeftForFrame`, under the rule of I148).
  (d) `CheckedRanges::Seen`, which small stores between draws ask, looks at large ranges only when a mark for their 2 MiB says so.
  Stray: that part 5.1 to 3.4 ms, 95 of 100 blocks pass whole. Tests: `agc_unified_draw_packs` (`testRuns`), `agc_unified_draw_chain`, `agc_driver_unified_draw_storm*`, `agc_driver_unified_block_checks*`.

- **I121. Work with occlusion counters goes to the graphics card when its submission ends.** No picture fault behind it. A game reads the counters of a frame on the processor and waits for them. The batch that held the last query of a submission stayed open until something else sent it: in Stray 1.84 ms
  after the last query, 0.17 ms now.
  Rule: (a) A dump of counters notes the open batch (`Runner::countersSerial`). The end of the submission sends that batch (`sendCounters`, `SubmitCause::Counters`), if it is still the open one.
  (b) Nothing is sent in the middle of a submission for this: that would split passes.
  In Stray it brings no frame time yet, because the record thread is still busy with the frame before. Test: `agc_driver_unified_query_rows` counts one sending for every submission with queries.

- **I122. A signal hands over the memory of the work that sent it.** Symptom (Astro Bot, 29 Dec): part way through the flight a white pillar beside the tower and 173 ms a frame of work on the graphics card, until the end; one run in several, depending on timing. A game submits work that waits for a label, writes the numbers for it and only
  then submits the work that stores the label. The wait was answered by our own store, and I16 and I24 took that as "says nothing about game memory": the waiting work kept the floor of its own submission, so it read old numbers, from the mirror or from the copies a builder had made ahead. Calculations that keep their state on the card never recover
  from one wrong step. All drivers since I16 have the gap, I119 made it likely.
  Rule: (a) Every store of a label notes the floor of the operation that made it (`Labels::Issued::floor`; for one word the highest floor of all its stores). A wait answered by that store takes it over for its queue (`Runner::takesOver`, `handedFloor`, second argument of `MemoryCore::RecordingSubmission`), for good: later submissions of the queue run after it.
  (b) The wait passes only when a whole collection that began after the floor has ended (`MemoryCore::CollectedEpoch`), because images learn of changes in open pages only from a collection. The helper `rc consume` makes it (`Intake::CollectedFor`) and wakes the record thread; that thread never collects for a signal itself.
  (c) A block of draws notes the check number before its copies (`Pack::epoch`). If the reader's floor is higher, the copies are made again before their first use (`renewPack`), in place and only while no draw of the block has been recorded; otherwise the numbers go into new room, because work in front of the wait keeps the old ones.
  (d) A new way for queues to wait for each other has to hand over the floor as well.
  Known limit: a draw or dispatch of queue 0 is decoded ahead of its waits without a witness (I23 covers the other queues). A descriptor in memory that changes between its decoding and the signal is read in the old state. Astro Bot and Stray never did that (0 of 37 million ranges compared).
  Numbers: Astro Bot has about 20,000 such waits up to the flight, 4 of 2 million copied numbers were really old. Time between the waiting submission and the sending one 0.1 to 2.7 ms, from there to the signal 5 to 24 ms. Flight 22.0 ms (21.2 before), the worst 5 % 30 instead of 35 to 40 ms.
  Tests: `agc_driver_unified_signal_handover` (10 cases; before the fix up to 16 of 16 rounds read old memory), `testASignalCarriesTheFloorOfItsWriter` (`UnifiedLabelTable.cpp`), `testWritesAfterASubmissionWaitForTheNext` (`UnifiedProtector.cpp`).

- **I123. A wait for the display hands nothing over, and a wait the game answers raises only its own queue.** No picture fault behind it. A wait for the display takes its ticket when its work is submitted (`CaptureRenderingWait`), so only flips sent before that can end it: nothing the game wrote later. It raised the floor of all work once a frame, right at the
  start of the main work: every page the game had written since was checked again, every signal behind it asked for a new collection, and `rc ahead` stopped in front of it.
  Rule: (a) A wait for the display and a flip only count the check number on (`BumpCheckEpoch`).
  (b) A wait that guest memory answers takes the check number of that moment as its floor, for the queue that waited; other queues get it through signals (I122). `BumpConsumeEpoch` raises the floor of everything and is left to changes inside the driver (`SetStagedHashes`, stack pages on Linux). The count of releases beside it is gone, `Pack::epoch` says the same.
  (c) What answered a wait stays found (`Runner::answer`): the wait passes when the collection has ended, also if the value changes meanwhile.
  (d) Whoever looks ahead looks past waits for the display (until I147 `rc ahead`, with the floor of each queue).
  Stray, switched inside one run: 1.98 ms a frame less (error 0.14), record thread 0.46 ms less (error 0.10). 007 after the cabin 20.5 to 18.6 ms.
  Tests: `testAheadTakesWorkInOrder`, `testKeptWorkIsLookedAtOncePerFloor` (`UnifiedRecordQueue.cpp`), the cases "the game signals" in `agc_driver_unified_signal_handover`.

- **I124. A wait that is reached late still sees a signal the game has cleared since.** Symptom (Astro Bot, 29 Dec): no picture after the start; queue 0x40 waits for 1, the label table holds 1, the game's memory holds 0. The console looks at a label all the time; we look when the record thread gets there, which can be a frame later (a pipeline is built, a collection runs). By then
  the game had set the label back to 0 for its next use, and nobody would ever store the 1 again.
  Rule: a wait passes if the newest store of its label answers it and was made after the work with the wait had been submitted (`LabelTable::NoteSubmitted`, `StoredSinceSubmitted`), whatever the memory holds now. A store from before the submission does not count: it belongs to the use before. A label that the graphics work itself sets back holds that newer store and does not
  pass. Ten starts of Astro Bot: four needed the rule for one to three waits, none hung. Tests: `testStoresAfterASubmission` (`UnifiedLabelTable.cpp`), the last case of `agc_driver_unified_signal_handover`.

- **I125. Many changed words of a page go to the card as one page with a mask.** No picture fault behind it. In Stray's heavy place 350 pages a frame are written by both sides, and they fall into 14,500 changed pieces; 170 of the pages hold 97 % of them. Every piece had its own copy, its own entry in the list, in the filter of pending
  memory, in the depth notes and in the table of blocks, and all that ran while the draws waited for the collection.
  Rule: (a) Four or more changed runs of whole words on a page that is resident as a whole become one `MaskedUpload`: the bytes from the first to the last change and one bit for each changed word. The shader writes only the marked words. Runs are never joined over the words between them: those may be newer on the card (I40, I42).
  (b) A page that is masked already takes every later change of whole words. The whole stretch is read again then, so every marked word holds the newest bytes.
  (c) No word may be named twice in a list (I66 (b)). `ResidentUploads::Settle` merges the pieces that touch a masked page into it when the list is taken: an older piece fills only words without a mark, a newer one overwrites, one across several pages is divided. A piece of uneven bytes takes apart that one page, never the others: the first
  version took all apart, 15 of 170 pages were left and nothing was gained.
  (d) Pieces and masked pages share one staging range, one table and one dispatch. A second dispatch with its own copy and barrier cost the card 0.15 ms a frame.
  (e) The filter of pending memory and the depth notes look at the changes of a page together (`SamePageRuns`); the depth notes look at the single changes only if the stretch touches a plane.
  (f) The marks of the last use (`Residency::TouchAll`) serve only the report of unused memory and are made there, no longer by the record thread every frame (0.29 ms in Stray).
  Stray, switched inside one run, (a) to (e): 0.48 ms a frame less (error 0.10), GPU 0.09 ms more (error 0.03). Counter: `[recode-upload-scatter]`, pages with a mask. Tests: `testManyChangesOfAPageGoAsOne` (`UnifiedResidency.cpp`, 400 random rounds, every byte), the masked cases of `agc_driver_unified_upload_scatter`,
  `testCpuWritesFindTheirPlanes` (`RecodeImageRoundTrip.cpp`).

- **I126. Pages that both sides write stay open while the game writes them.** No picture fault behind it. A page the card had written once, often while loading, was closed again at every collection (the note of the card's write is never taken back). In Stray 650 of 900 write faults a frame hit such pages, on the two threads
  the frame waits for (`RenderThread`, `RHIThread`: 6.3 ms a frame in the handler, half of it waiting for the lock of the memory core).
  Rule: (a) Such a page stays open under the same conditions as any other: written in 3 of the last 8 frames. It closes after 8 frames without a change (`PageTable::staysOpen`).
  (b) It is compared with its old content at every look, never by hash. A landed result changes the page and its old content together; a hash from before would call a value "unchanged" that the game has just set back.
  (c) An open page faults no more, so a store of an equal value cannot be seen. What needs the proof of a write (I40: the card alone has the newest bytes) takes it from `NoteWriteProof`: every fault, every load into the page and every stale fault notes it, the next content check takes it. A page with that note (`mirrorAhead`) closes at the
  next look and is not sent before the game has written it.
  (d) Stores of the driver into guest memory (I42) are no change by the game: they neither keep the page open nor take the note of (c).
  (e) Only pages with a change are reported as changed by the game (`withoutQuietOpen`), otherwise every open page would wake its readers at every collection.
  (f) A page that the card has written and that is not marked as shared still closes at every collection: it has no old content to compare with.
  (h) The black fades of Stray seen while the second write was tried as the limit (29 Dec) had another cause: I142.
  (g) A store of the driver that settles an open page sends the changed words, no longer the whole page.
  Stray, switched inside one run: 0.81 ms a frame less (error 0.11), record thread 0.85 less, GPU 0.40 less; faults 860 to 445 a frame, the two threads spend 2.4 instead of 6.3 ms a frame in them. Counter: `[recode-memory]`, "shared pages left open". Tests: `testSharedPagesStayOpenWhileWritten` (`UnifiedPageTable.cpp`), `testSharedPagesStayOpenAndExact` (`UnifiedGpuOwned.cpp`: a random mix of stores, loads, results, landings,
  labels and write-backs; every word of both copies after every step). Seven faults put in on purpose were all found by it.

- **I127. The addresses of mapped memory are known without the lock, down to single spans.** No picture fault behind it. The cache in front of the residency lock had 65,536 shared places and knew only whole pieces of 64 KiB. In Stray 11 % of the questions met a foreign entry or lay in a page that is mapped in part (the 1,000 occlusion results
  of a frame), and the record thread waited for the thread that uploads memory: 0.8 ms a frame, 1.65 while more was collected.
  Rule: `MappedPages` is a table over the whole mirror window, one bit for each page, made in leaves of 64 MiB; spans inside a page that is mapped only in part are kept one by one. Everything in it is forgotten when memory is unbound (`Residency::Unbinds`) or the device changes. It never says "not mapped": that still takes the lock. Questions with the lock: 1,100 to 55 a frame.
  A whole span (`Translate`: buffer, offset, address) comes from the same table; in the cabin of 007 that lock took 0.3 ms a frame. The buffer of the window is read after the address and counts only while no device was replaced in between (`detaches`). Not timed on its own.
  Test: `testMappedPagesKnowPartsOfAChunk` (`UnifiedResidency.cpp`).

- **I128. A collection asks nothing twice.** No picture fault behind it. In Stray the recorder waits 4 to 5 ms a frame for memory collections (2.6 a frame, 9 to 10 ms in sum), and the frame loses about half of what they take.
  Rule: (a) A page is compared with its old content in one sweep that marks the changed words (`CpuCacheProfile::ChangedWords`, AVX2 with a plain fallback); the pieces come from the marks. Only beside bytes that the write log names as written by the card is it compared byte by byte (I66 (e)).
  (b) The hashes of pages kept open lie in one flat table (`PageHashes`); they are worked out before its lock is taken.
  (c) Whether memory is on the card comes from `MappedPages` (I127) first; the ledger is searched only for what is not known there. The table belongs to one state of the bindings (`LearnedAt` against `Residency::Unbinds`): after an unbind inside the same call it must not be asked.
  (d) New faults are found through the marks of their regions (`forEachDirtyRegion`), no longer by looking at every region.
  (e) The list of open pages is sorted already; only what was added is sorted and merged in (`sortPages`).
  (f) A page is still resolved to its second view before and after it is copied: the view can change without a new mapping number.
  Stray, switched inside one run (all but (b)): 0.71 ms a frame less (error 0.10), a collection 2.33 to 1.99 ms. Tests: `testChangedWords` (`UnifiedCpuCacheProfile.cpp`), `testPageHashesAgreeWithAMap` (`UnifiedPageTable.cpp`), `testSharedPagesStayOpenAndExact`.

- **I129. A version of an image table that comes back is still there.** No picture fault behind it. 007 gives every material its own version
  of a small table (3 to 16 images). The cabin uses about 216 versions a frame, 195 of them the same as in the frame before. The recorder kept
  8 versions of a family (lineage) and gave up the least recently used one, so in a round of 23 every version was gone when its turn came:
  132 tables a frame were made again, each with a new map buffer.
  Rule: (a) How many versions a family keeps depends on the size of the table (`Tables::VersionsKept`): together 16,384 images, at least 8 and
  at most 64 versions. The builders recognise at most 64 contents of a program (`ResolutionKeyEntries`), more would never be found again.
  (b) A kept version has missed everything since its last use. It catches up on changed memory by itself (stamps and notes of its last bind);
  retired records and new records at the address of a waiting image are told to its whole family (I20, I50). A new kind of event has to reach
  every version that is kept, not only the last one.
  (c) A table of up to 16 images asks the change log about each of its images. Walking the list of all changed places takes longer, the answer
  is the same (I50 (g), I56).
  Counted in the cabin of 007: 132 to 7 small tables made again a frame, all work on image tables 3.8 to 2.9 ms. Not timed on its own.
  Not covered, before this change neither: a picture the card drew, whose memory the program then paints or a buffer job then writes, still
  shows the old picture or nothing when it is read through a table (`gpuNewer`, `handedToWrite`). `AGC_STORM_OVER_DRAWN=1` turns these cases
  on in the test. No game is known to show it.
  Tests: `agc_driver_unified_table_storm` (random changes by program and card, tables whose content goes round; with the old limit it makes
  1,187 of 1,200 tables again), `agc_unified_table_mirror` (`testVersionsKeptDependOnTheSize`).

- **I130. A new version of a very large image table looks at each image once.** No picture fault behind it. 007 has nine families of tables with
  3,400 images. 18 new versions a frame, each with about 8 changed images, cost the recorder 0.1 ms apiece.
  Rule: (a) The places changed since the last use are sorted and joined (`ChangeFeed::JoinedSince`), and each image is looked at once, with the
  newest note of all places that touch it. An older note could hide a change (`checkedNotes`). Before: 164 places, 3,100 comparisons and
  335 finds for 51 images.
  (b) An image that waits because its memory holds another shape (I20) is woken by a new record only if that record could serve it
  (`Images::MayServe`: the same backing, or the same picture with more layers) or if its shape is no longer remembered as overwritten
  (`overwrittenShapes`). Of 255 woken a frame 6 found something. Until then it keeps its place in the waiting list, and the same place is
  never listed twice.
  (c) A family copies the version before, instead of taking it over, only after one of its last 64 versions was asked for again
  (`Tables::RecentIds`). A lower number does not mean that: several builders number the versions.
  Tables of more than 1,024 images are always taken over (`Tables::CopiesVersions`): a copy shares its columns, every change then copies 64
  entries first, and that costs as much as making the version again (93 against 49 us).
  (d) `TableFamily` holds all there is about a family: its tables with their place in memory, the last version, the lately used ones. Whoever
  gives up a table calls `leaveFamily`, or a pointer to it stays behind.
  Counted in the cabin: a version of such a table 110 to about 60 us. Together with I129 and I127 the 007 cabin went from 25.0 to 22.7 ms and the scene after it from 18.2 to 16.7 ms (one run each).
  Tests: `agc_unified_table_mirror` (`testJoinedPlacesCoverTheSameMemory`, `testRecentIdsForgetTheOldest`), `agc_unified_images`
  (`testWhichRecordMayServeAWaitingShape`), `agc_driver_unified_table_storm` (two shapes on one memory, pictures overwritten whole and by half).

- **I131. An image record made ahead is checked when it is first used.** Found by the random test of the image tables; in games it would show as a
  texture that stays old. A lookup on a builder makes a record, and the recorder fills it with the next pictures it brings up to date, maybe long
  before the first draw or job that shows it. When the memory changed in between (by a buffer job or by the program), the first use took the old
  content as fresh. A table then kept it until the memory changed once more, since it follows only the changes after its first bind.
  Rule: `SurfaceTable::Seed` compares the age of the content with the change log and queues the record again if its memory changed. A record that
  somebody else made comes into use only through `Seed`.
  Tests: `agc_unified_images` (`testARecordMadeAheadIsCheckedAtItsFirstUse`), `agc_driver_unified_table_storm` (`AGC_STORM_SEED=7930` failed in the
  first submission).

- **I132. The record thread does not wait for, or work out, what another thread can do.** No picture fault behind it; three small places in the cabin of 007.
  (a) The report at the end of a frame (`finishTrailingFlip`) needs the driver's one large lock. When that is taken, the entry goes to the thread for releases. The map of open entries has a lock of its own (`trailingMutex`).
  An entry only marks its own flip as finished, so the order between two of them does not matter.
  (b) Preparing the arguments of indirect draws ahead records waiting uploads only when one of them touches these arguments (`UploadsPendingBeside`), not whenever any upload waits.
  (c) The builder works out the number under which the record thread finds the setup of a compute job (`Draw::computeShape`, `DrawChain::ComputeShapeOf`). The number is made of addresses of the program's parts; a setup keeps these parts alive (`Chain::opener`), so an
  address cannot come back with another program while its setup is held. A setup without its opener breaks this.
  Record thread, 007 cabin, by samples: finding a setup 0.30 to 0.07 ms a frame, the report 0.28 to 0, the arguments 0.19 to 0.08. Fetching the draw state into the cache two draws early was tried with it and gave nothing.

- **I133. A draw that picks its pictures from a table by constants is replayed like any other.** No picture fault behind it. 007's materials name their pictures by an index into one table of 18,960 entries, and the recompiler makes a column of one entry for
  each such index (`TableColumn::selected`). Read lists refused every image table, so 1,310 draws a frame in the cabin were captured and resolved in full on the builders, 43 us each.
  Rule: (a) A read list follows the words that pick an entry (the buffer descriptor of the table and the offset) without making them keys, works out the place for every draw (`runPickSteps`, `placeEntry`) and reads the 32 bytes again (`RunState::picked`).
  What the entry holds is never a key: with resources in the heap the compiled result does not depend on it.
  (b) A list is learned only if it makes the same column as the full capture, word for word (`learnPicks`). An offset outside the table, an entry cut off by its end and every other kind of column go the full way.
  (c) The entry is read at the draw's place in the stream (`TableUpdates::Read`), as in the full capture, and its memory belongs to the draw's reads.
  (d) The map of such a table is found by what it shows: shader, samplers, place and words of every entry (`PickedTables`). Only a map that cannot change any more is kept (`TableMirror::Stays`: the recorder binds every picture, none is written, no owner and no
  placeholder in it), for 120 frames after its last use.
  (e) The words come from an evaluation tape made in our own code (`SourceNodes`). A change in the files of the recompiler would throw away the compiled shaders of every game.
  Tests: `agc_unified_read_list` (`testPickedEntriesMatchTheCapture`: 4,000 random changes against the full capture), `agc_unified_replay` (`testPickedEntryReplays`, `testPickedTablesAreFoundByContent`), `agc_driver_unified_draw_storm` (a quarter of the draws picks).
  007 cabin, one run each: builders 119.5 to 87.9 ms of processor time a frame, all threads 271 to 233, frame 22.5 to 21.3 ms.

- **I134. A descriptor slot belongs to a view, not to the view's handle.** The cause of a rare wrong picture in `agc_driver_unified_table_storm` (about one job in ten million showed the content of another texture).
  The slot table finds a slot by the handle of the image view. The graphics driver gives the handle of a destroyed view to a new one. If a holder of the old entry still lived at that moment, the table took the new view for the known one and the shaders went on
  reading the memory of the old image. Shown by an event record on 30 Dec (`work/lane/kept-i134`): one thread destroyed the images of a finished batch, the recorder made a view that got the handle of one of them and asked for its slot, and only then
  the first thread let go of the lease; the job that read the slot showed the old image. In 007 about 50,000 handles come back in 90 s, up to now always after the last holder had gone.
  Rule: (a) `SlotTable::ImageSlot` answers from an entry only if the entry was made for the same image (`viewOwner`, compared by control block); a handle that names another view is written again in place, also while an old holder lives.
  (b) Every caller that binds a view of an image names the image, not only the lease of its record.
  (c) A cache that is keyed by a Vulkan handle also compares the object that owns the handle (`Pipeline::AcquireFramebuffer` does the same).
  Test: `agc_unified_heap` (`testReusedHandleIsWrittenWhileAnOldHolderLives`; fails with the driver before). The report counts them as "for a new view under an old handle".

- **I135. A stored plan follows the images a shader writes when they move, not only the ones it reads.** No picture fault behind it. 007 has about 73 compute jobs a frame that write an image at another address every frame; each of them tried up to 32 stored plans and
  was then built in full.
  Rule: (a) `Plans::PlaceImages` gives every image of a stage its own use, by address and by whether it is written; if one image or one use is left over, the plan doesn't follow moves.
  (b) A written image that moved is reported (`ResolvedDraw::writtenMoved`) and its new range is noted as written by the GPU before the job is handed on (`finishReplayed`, `noteTargetWrites`), as the full path does (`storageImage`). Without the note a lookup or a new
  record would take the content of guest memory for current.
  (c) Only with the image table: without it the resolver keeps its own list of written ranges, and such plans stay where they were learned.
  (d) The recorder takes the image from the job, never from its record plan.
  Tests: `agc_unified_replay` (`testWrittenImageMoves`), `agc_driver_unified_dispatch_storm` (518,400 jobs, a sixth of them store or load moving images, 0 wrong), `agc_driver_unified_table_storm`.
  007 cabin, one run each: 233 to 222 ms of processor time a frame, frame 21.3 to 20.7 ms.

- **I136. A stored plan knows its pipeline, and nothing found on one device is used on the next.** The builders looked up the pipeline of every replayed draw again (about 2 us), although a plan always leads to the same one; when render targets move, the cache of each thread
  missed as well. Rule: (a) The first draw of a plan publishes the pipeline and its layouts in the plan (`Plan::pipeline`); the draws after it take them from there. What depends on the draw itself (`ShapeOf`, `NamesBuffers`) is still worked out for each.
  (b) A found pipeline counts only until the recorder leaves its device (`RecordAhead::Detachments`, raised in `DrawRecorder::Detach` before the layouts are destroyed). The handles of the device and of the heap don't tell: the next device can get the same values.
  The first version went without this and crashed in `agc_driver_unified_draw_storm`, which replaces its device; the caches of the threads had the same gap. (c) An entry of an earlier device stays readable for whoever holds it, the new one takes its place (`PipelineSlot::Publish`).
  (d) Packs that come back are kept (up to 1,024, half of the idle ones are given up every 4,096 returns) instead of being freed above 256 and faulted in again.
  Tests: `agc_unified_record_queue` (`testAPipelineOfAnEarlierDeviceIsNotOffered`), `agc_driver_unified_draw_storm`; a counting build compared 400,000 pipelines from plans with the usual search, none differed.
  One run each: 007 cabin 222 to 218 ms of processor time a frame, a builder thread 10.4 to 9.6; no change of the frame time in 007, Stray and Astro Bot.

- **I137. The builder answers what a block of draws has to know about its memory, and names what it left open.** No picture fault in a released version. After I120 the record thread still asked about 27 ranges for every block of draws: 3.9 of its 18 ms a frame in Astro Bot, 2.8 in Stray, 2.1 in 007, its
  largest part in all three. None of that depends on the record thread: the memory of a submission is collected before a builder starts (I105), and what the game writes later does not count for it (I16).
  Rule: (a) Right after a draw or compute job is packed, its builder asks whether the ranges are settled and mapped and where they lie in the mirror (`Writer::AnswerMemory`, `Pack::answers`, `served`, `places`). An answer holds up to the check number it rests on: the number of the moment for a quiet page, the floor of
  the submission for a page that was only compared (`Answer::settled`). If the floor of the queue is higher when the block is recorded (I122), the old check runs. The same after a change of the mirror (`Pack::removals`).
  (b) What stays open is named, never dropped: ranges one by one (`openRuns`), inputs and constants **by the draw that uses them** (`leavesInputs`, `leavesConstants`), not by the draw that brought them into the block. A block is often taken up again in the middle, after a pass or a wait. The first version noted it only
  at the draw that brought a constant; the draws behind it then sent address 0 to the card, and Astro Bot and Stray lost the device within a minute (30 Dec). The storm tests were silent, because none of their constants was larger than 4 KB: now three sizes up to 72 KB are shared by several draws and written while they are used.
  (c) Everything that depends on what the record thread did in between stays with it (`holdBlock`): targets of the pass, ghosts, unsaved images, collections under way, copies not recorded, queued stores. A block that fails there goes the old way for the rest of the scope (`PackUse::mixed`).
  (d) The encoder thread takes places from the block itself; what the record thread sends comes first. It counts every input and constant without a place (`Expander::Unplaced`, `[recode-encoded-draw-unplaced]`): anything but 0 is a fault.
  (e) Constants of more than 4 KB are read in place if their memory is settled, whatever the program (before: only programs with a page table). Small stores between draws ask for the pages a block has read only when such a store comes (`settleSeen`).
  (f) Compute jobs of queue 0 travel in the same batches as draws (`holdDispatch`): the lane no longer works them out itself, and they get blocks and answers like draws.
  Record thread, block checks, one run each: Astro Bot 3.9 to 1.7 ms, Stray 2.8 to 2.2, 007 2.1 to 1.6; frame time within the spread of the runs.
  `APS5_RECODE_BLOCK_ANSWERS=0` brings the old check back. Tests: `agc_unified_draw_packs` (`testAnswers`, `testPlacesOfThePack`), `agc_driver_unified_draw_storm*` (0 of 491,520 draws wrong; fails with the first version), `agc_driver_unified_dispatch_storm`.

- **I138. A store of our own closes no page while nobody reads the older write tracker.** No picture fault behind it. `GuestMemory` still kept the tracker of the shared core up to date: each landed result, label or driver store walked its pages before and after and closed them again, so that a later reader could tell the
  game's writes from ours. With our core nobody reads it. The game's next write then faulted on a page our page table had left open ("stale" fault): 190 to 225 of 670 fault calls a frame in Stray, 80 to 110 of 185 in Astro Bot, 40 to 50 of 300 in 007, each with a wait for the lock of the memory core.
  Rule: (a) `MemoryCore::Install` calls `GuestMemory::TrackWritesOnceRead`. From then on stores and results of the card are only stamped until somebody walks the tracker for the first time (`WriteTracker::read`); after that everything is as before. The shared core never calls it and keeps its behaviour.
  (b) A reader that comes late learns of everything before it: pages that were never walked count as written.
  (c) Windows only. On Linux the watch belongs to the kernel, and a store has to be announced to it.
  Stray, switched inside one run: 0.81 ms a frame less (error 0.10); Astro Bot and 007 within the error (-0.16 and -0.26). Test: `agc_unified_own_stores` (with our core and as the shared one).


- **I139. Unread memory sleeps sooner, also where the card once wrote.** No picture fault in a released version. More than half of what was collected at the start of a frame had no reader: 2,200 of 3,080 changed pages in Stray, 1,170 of 1,750 in Astro Bot. The collection stands in front of the first draw, so its length is frame time.
  Three things kept such pages awake (I68).
  Rule: (a) A page the recorder had to wake may sleep again after 128 frames (`SleepRules::wokenFrames`), no longer after 2,048. If the recorder has to wake it again in the 128 frames after that, it stays awake for up to 2,048 (`noteWoken`, `restless`).
  (b) A page both sides have written may sleep like any other (I68 (f) no longer holds for pages marked as shared). Its old copy stays, landings go on updating it, and the reader that wakes the page gets exactly the changed words. Pages with results of the card that are not marked as shared, and pages the mirror is ahead of, still never sleep.
  (c) An old copy may only be made while the page is closed or the whole page is being sent. `FinishHostWrite` made one from an open page that had none: whatever the game had written there before and nobody had sent yet was lost with it. Possible before as well, for a page that became shared in its sleep; found by the random test, never seen in a game.
  (d) `SleepGeneration` counts for each half of a region (2 MiB) by itself. Before, a half that got its first sleeper beside a sleeping other half raised nothing, and a remembered search for pointers into it stayed valid.
  Tried and dropped: letting memory near pointers of unknown reach (I68 (g)) sleep again after 256 frames. The pointers come back in every frame, and Astro Bot stood still for 3.6 s at a change of scene.
  Stray, one run each, together with I138: 21.0 to 19.5 ms, first collection of a frame 6.0 to 4.0 ms, second 2.0 to 1.6. Astro Bot 19.9 and 19.5 (before 20.7 and 19.9), 007 unchanged.
  Tests: `agc_unified_page_table` (`testPagesWokenOftenStayAwakeLonger`, `testEachHalfWithItsFirstSleeperIsNoticed`), `agc_unified_gpu_owned` (`testSharedPagesStayOpenAndExact` with sleeping pages: 15,000 random sequences of 1,500 steps, every word after every step).


- **I140. An open page the card has no copy of is settled as well.** No picture fault behind it. An open page counts as unchanged when its checksum equals that of the bytes last sent to the card. Pages the card has no copy of (constants that are only ever copied, memory whose mirror was given back) never sent any, so they had no checksum and looked changed at
  every collection: 535 of 1,740 changed pages a frame in Stray, 830 to 1,980 of 5,300 in Astro Bot. Each was taken, reported to the change log, and the builders compared again whatever they had read there.
  Rule: (a) After such a page was reported once, the checksum of its present content is kept (`MemoryCore::SettleUnmirrored`, called by `ResidentUploads::snapshot` for every whole page no piece of the mirror covers). A page only part of which was sent still has none.
  (b) This happens under the lock of the uploads, like the first upload of a page that gets its copy (`Prepare`). Otherwise an older checksum could replace that of the bytes just sent.
  Found while pages were left open after their first write: with 8 quiet frames 59,000 pages a frame looked changed and Stray took 35 ms.
  Test: `agc_unified_residency` (`testPagesWithoutAMirrorSettle`, fails without the rule).


- **I141. Uploads of a page and more are gathered in memory the card reads itself.** No picture fault behind it. The collection copied changed memory into memory of its own, and the record thread copied it once more into a staging buffer: 7 to 21 MB a frame through its own cache.
  Rule: (a) `UploadRooms` are blocks of 1 MiB the processor writes through its cache and the card can read. The collection puts every piece of 4 KB and more there; the record thread only writes the copy command (`recordFromRooms`). Smaller pieces and masked pages still go through the staging buffer, because the scatter job wants them side by side.
  (b) A block belongs to every batch that has pieces in it (`kept`) and to the collection while it still has room. It is used again when only the pool holds it. The bytes behind the last piece may be written while the card reads the pieces before them.
  (c) Copies of one take may not overlap: their order inside one command buffer is not defined. So blocks are read directly only after `KeepNewest`; without the scatter job everything takes the old way.
  (d) Only the record thread makes blocks (`supplyRooms`, as many idle ones as the last takes needed, at most 128). If none is idle, the piece goes the old way. Memory the processor reads through its cache is needed, since checksums are taken from the copy; without such memory there are no blocks.
  Record thread, uploads: Stray 0.66 to 0.37 ms a frame, Astro Bot 1.50 to 0.84, 007 0.44 to 0.35. Together with I140, one run each: Stray's median 18.2 to 18.5 ms (before 18.6 to 18.7), Astro Bot 19.4 (before 19.5 to 19.9), 007 unchanged.
  Counter: `[recode-residency]`, "of them without a copy". Tests: `agc_unified_residency` (`testLargeUploadsLieInRooms`, `testRangesLargerThanARoomAreDivided`), `agc_driver_unified_memory_copy`, the storms.


- **I142. A clear through compression data does not touch a picture that is newer than it.** Symptom (Stray, 29 and 30 Dec): in one frame everything but the far sky goes black, stays black for 0.4 s and comes back within a second, up to several times a minute while the game changes its render resolution.
  Cause: the game clears a 4K picture by filling its DCC with "black, alpha 1" and later puts a volume of its fog at that place. A compute job writes the volume through a descriptor that names no DCC. Then a draw binds the volume as a target, and only now the driver learned where its DCC lies, found the old fill there and carried it out: the fog got the density 1 everywhere.
  The fog blends 90 % of its last frame into every new one, so one wrong step stays visible for about 40 frames. The pushed driver has the gap as well; it showed less often there, because the game stays at its lowest resolution when a frame takes 35 ms.
  Rule: (a) Every write that may touch metadata counts a clock on (`MetadataClears::Clock`), and a picture remembers the clock at each real write (`Surface::contentClock`: draws, stores, resolves, applied clears). A clear whose write came before the content is not applied (`PrecedesContent`), whatever the access.
  (b) It goes back to the early writes for the next picture at that place (I8), and this target does not claim it again (`LeaveToOthers`, `leftThrough`).
  (c) A picture nobody has written since it was made from memory has the clock 0, so I39 holds. Marks that arrive late (stores a shader reports, landings, new stamps after a write-back) do not move the clock: they would hide a clear that is still due.
  Found with a film and a log laid side by side to 3 ms (`work/blocks/filmalign.py`): the first black picture is the one with the late clear. Counter: "metadata clears ... older than the content". Tests: `agc_unified_metadata_clears` (`testAClearOlderThanThePictureIsLeftForTheNext`, `testTheSameClearWrittenAgainIsNew`).


- **I143. Results of the card reach the game in slices, and the thread that polls for them is woken.** No picture fault behind it. Stray reads 1,000 visibility queries a frame. Each comes back as a clear, two counters and a label; a list of 2,400 entries fell into 113 windows, and every window went through the allocation, view, change and tracker notes of
  `GuestMemory::WriteTogether`: 0.57 ms, with the game waiting. The game's `RenderThread` polls with `scePthreadYield`. After 512 tries it slept 1.4 ms, seven times a frame, and nothing woke it when the results were there; the wake-up came when the card was done, before they were in memory.
  Rule: (a) `MemoryCore::StoreParts` writes up to 64 parts in the order of the list under one hold of the core's lock. The note of I42 and the bytes lie in the same hold, so one note is enough; the change log is told once before and once after each page.
  (b) A page with bytes of the card that have not landed, memory without a second view and an old write tracker somebody asks (`StoresUntracked`) take the way of I114. A list is never sorted: a label may not overtake the data before it.
  (c) `KernelWakeSleepers` comes after the bytes are in guest memory (end of `LandingList::Land`, landed copies). The wake-up at the end of a batch stays for labels the card writes itself.
  (d) A polling thread compares the count of wake-ups it saw at the end of its last yield, so a result that lands between its look and its sleep is not missed. The millisecond stays as the limit.
  Switched inside one run in Stray: 0.26 ms a frame less (error 0.07), the slices alone 0.06 (error 0.08). Counter: "pieces ... stored in slices". Tests: `agc_unified_gpu_owned` (the random memory model stores several parts), `agc_unified_pending_ranges`, `agc_unified_polling_sleep` (485 to 6 us until a result is seen, none of 20,000 missed).


- **I144. A page both sides have written opens without the core's lock, and never without a copy of its old content.** In Stray 246 of 458 write faults a frame hit pages the card has written at some time; each took the lock of the memory core, and the game's threads waited 1.35 ms a frame for it.
  Rule: (a) The fault marks the page as opening, copies it, hands the copy over in a list (`openedImages`), opens the page and takes the mark away. Whoever else opens such a page changes its state first and copies it then: `keepSharedPreImage` waits for an opening under way and looks whether there is a copy already.
  (b) Everything that looks at the old copies goes through `MemoryCore::sharedImages()`, under the core's lock; it takes the list in first, the oldest copy of a page stays.
  (c) Whoever takes written pages takes the list in before they are closed (`closePages`), and `narrowShared` compares with what was there then. A copy made later holds the game's last writes already: a page that became shared while it was open has no older one, and those writes would never be sent.
  (d) Results of the card change a page and its copy together. While a copy is made none may land in the page: `SideGate` keeps the two apart. The fault steps back while a result lands (`Yielding`), the result waits only for copies already begun (`Leading`). Inside `Leading` nobody may ask the page table: its lock may be held by someone who waits for the opening.
  (e) Stores of the driver (I42) need no gate, their bytes are noted and sent whatever the comparison says. The same goes for a host write that a collection overtook (`FinishHostWrite`), also if it covers the whole page.
  (f) `Unregister` forgets everything about its pages, also the card's writes that have not landed: they would be cut out of every upload of the memory that comes to that address next.
  Tests: `agc_unified_gpu_owned` (`testResultsLandBesideOpeningPages`: three writing threads, one landing thread and a collection, pages that open again and again; `testAWriteDuringACollectionHidesNoEarlierOne`; `testSharedPagesStayOpenAndExact`). A test in which pages open only once finds neither a missing gate nor a missing copy.
- **I145. An upload of a page both sides write reads what the next comparison measures against.** Found with the test of I144, not seen in a game; possible as long as such pages are compared at all (I40). The comparison works on a copy of the page, the upload read the memory again a moment later. If the game wrote in between and the old value came back before the next comparison, that one found no change and the card kept the value in between.
  Rule: (a) `ResidentUploads::copy`, the one place where uploads read, asks before it reads whether a shared page of the range is open (`UploadReadStamp`) and afterwards whether one opened meanwhile. Then the bytes come from the page's old copy, or from memory once more if the page is closed again (`SettleUploadRead`).
  (b) Bytes that were stored beside since the last comparison come from memory; the next one sends them in any case.
  (c) A page looks closed between the change of its state and the change of its protection, but can still be written. Whoever closes pages therefore holds a `CleaningScope`, and the check before the read counts a scope under way like an open page.
  (d) Pages only the game writes need none of this, they are sent whole whenever they were open. Pages that stay open keep the hash of the bytes that were sent (`StageBusy`).
  (e) The comparison keeps the pages it read (`ComparedPages`, one set per thread), and the upload takes its bytes from there (`TakeCompared`), without a lock and without reading again. They hold as long as no other comparison ran, nothing was written through a view or stored beside, and no memory was mapped anew; otherwise (a) applies.
  Tests: `agc_unified_residency` (`testUploadsOfASharedPageMatchItsCompare`, a fixed order of events, also with two collections that hand over in the wrong order), `agc_unified_gpu_owned` (`testResultsLandBesideOpeningPages` with values that come back).
- **I146. The old contents a landing compares with are what the card had, not what is in memory.** Found by reading, confirmed in Stray on 30 Dec: in four minutes 11 landings would have overwritten 4,458 bytes the game had just written, zeros with the card's old 0xffffffff. Every driver before has the gap.
  Where a job's range covers a page only in part, or the page stays open, the recorder notes the old contents and the landing writes only what differs from them. They were read from memory while recording. What the game had written there since the last collection was not on the card yet: its older value then looked like a result and went over the game's.
  Rule: (a) `mirrorKnownWrite` takes the old contents with `SettleCardRead`, for an open page from its old copy.
  (b) Unlike an upload (I145 b) it takes bytes that were stored beside from the copy as well: the card does not have them yet.
  (c) A byte that is unlike the result but whose old content equals it belongs to the game: it stays and is sent to the card (`landDiffThrough`, foreign bytes).
  Test: `agc_unified_gpu_owned` (`testALandingKeepsWhatTheGameWroteSinceTheCompare`).
- **I147. Builders hand over by themselves, and nobody looks at an operation ahead a second time.** No picture fault behind it. In Stray `rc commit` was woken 200 times a frame to push what a builder had just finished. `rc ahead` looked at 1.78 million operations in a run and took memory for 2,521 of them (007 6,339 of 1.44 million, Astro Bot 536 of 1.94 million). They cost 3.5 and 4.5 ms of processor time a frame; both threads are gone.
  Rule: (a) Whoever finishes a build asks for the handover of its queue (`askCommit`). One does it for all: the first to raise `commitsAsked` hands over, the others only leave their number, and it goes on until it has answered every one. A build is marked as done before it is asked for, so none stays behind.
  (b) A queue is handed over under its own lock (`commitMutexFor`), also by a lane that waits for room (`drainQueue`). Nobody calls `askCommit` with that lock held.
  (c) What the builder has taken ahead (I65) is the only look ahead. The rest the recorder does in its turn; it checks everything anyway. With fewer than eight processor threads nothing is taken ahead (`RecordAhead::OnBuilders`).
  Result, Stray, switched every 32 frames in one run: -0.29 ms a frame (error 0.08). Tests: `agc_unified_record_queue`, `agc_driver_unified_draw_storm`, `agc_driver_image_table*`.
- **I148. A page that later collections of a frame leave alone counts as unseen.** The first collection of a frame compares every open page, later ones leave pages that stay open to whoever reads them. That held for pages only the game writes, and nobody told the others: a question to the change log, a table that remembers regions and a shader that works out its own addresses took such a page for unchanged until the next frame, although the game may have written it for the very work that asked. No picture fault is tied to it; every driver since 28 Nov has the gap.
  Rule: (a) A page is left only if nobody follows its changes (`mayLeave`): it is not watched (I68 c), nobody asked the change log about it for 8 to 16 frames (`askedNow`, `askedBefore`), it does not lie near a pointer of unknown reach (I68 g), and the mirror is not ahead of it. All others are collected every time.
  (b) A page that was left carries a mark (`left`, one set for odd and one for even frames) until the first collection of a later frame has looked at it and its notes are written (`ForgetLeft`). For questions it counts like a sleeping page (`AskedAsleep`, `AppendSleeping`): it may have changed.
  (c) Readers that name their memory need no mark. The page is open, listed and not checked in this round, so they collect it themselves.
  (d) Before the first page of a 2 MiB block is left, the block is marked (`leavingHalves`) and the page collected once more. A shader with unknown addresses that points into such a block finds it (`UnseenHalf`), collects it and keeps it awake for good.
  (e) Pages of both sides are collected every time, as before. Leaving them brought 0.35 ms a frame in Stray only as long as nobody was told; under this rule it cost 0.24 (error 0.05), 0.5 on the record thread: too many ask about them.
  Stray, switched every 32 frames in one run: +0.06 ms a frame (error 0.06), record thread -0.06 (error 0.07). Kept because it is exact (user, 30 Dec).
  Tests: `agc_unified_page_table` (`testOpenPagesLeftForTheFrame`, `testAWatchedPageIsNeverLeft`), `agc_unified_gpu_owned` (`testSharedPagesStayOpenAndExact`: after every collection the card has all pages that are not marked).
- **I149. An upload is announced before the notes of card writes are read, and an operation that must not pass one asks for the announcement.** Symptom: a result of the card is gone, the memory is as the game left it. Only the first write of the card into a page is at risk; later uploads of such a page carry nothing but the words the game changed. Seen in `agc_driver_unified_dispatch_storm`, once in about 1,700 laps; no picture fault is tied to it. The gap came with the short path of dispatches (`361cf3f524`, 28 Dec).
  Cause: a collection looked for newer writes of the card, copied the page, and only after that raised the flag "uploads wait" (`pendingWork`). A dispatch that noted its write and asked for the flag within these 3 us saw nothing and went ahead. The next one recorded the old page over its result. Waiting for running collections (I18) didn't help here: a block of dispatches waits once for all of its memory, long before the last of them is recorded.
  Rule: (a) The announcement is the filter of I28 (r). Under the upload lock it is set first, then comes a full barrier, and only then are the notes (`GpuWritten`) read, the bytes copied and the memory shown as mapped. Whoever writes on the card notes first and asks afterwards (`UploadsAnnounced`, `UploadsPendingNowOverlappingRanges`). One of the two always sees the other.
  (b) `UploadsPendingNow` means "uploads are ready to be recorded". It is for the start of a row or a pass, which takes along what is there, never for the question whether an operation may go ahead.
  (c) A call that leaves nothing waiting takes the announcement back (`clearFilterLocked`). Otherwise changed memory the card doesn't have would keep draws with unnamed reads off the short path.
  Tests: `agc_driver_unified_first_writes` (1,536 pages a lap written for the first time, while the game writes beside and a collection takes the same page; 424 of 847,872 writes lost before, none after), `agc_unified_residency` (`testUploadsAreAnnouncedBeforeAnyoneCanPassThem`), `agc_driver_unified_dispatch_storm*`.
- **I150. The end of a host write also counts for pages the game's writes beside it have opened meanwhile.** Symptom: data read from a file stays wrong on the card for good. Found while looking for a green glow in Stray's alley (30 Dec, one start in eight with a cold file cache, a group of lamps thousands of times too bright until the end of the run); it is the gap I11 left. That it was the cause of the glow is likely, not proven: counted on 30 Dec, the old rule would have dropped 10 pages in one of three cold starts of Stray (8 of them inside one 18 MB read into a texture), 440 in a flight in Astro Bot and 262 in the cutscene of 007. On part of them the card already had the new bytes; the others stay wrong.
  Cause: Windows writes an overlapped read through its own locked view of the pages, so nothing stops it when a collection closes them, and nothing reports it. A collection closes a page, copies it for the card and takes its hash only afterwards (`storeHashes`). If the file's bytes arrive in between, the hash describes what the card does not have. As long as the page stays closed, the end of the read opens it and it is sent (I11). But when the game writes into two pages beside it, the whole 64 KiB open at once and the page is marked "opened as a neighbour": the next collection compares its hash and finds it unchanged. The end of the read saw an open page and left it alone.
  Rule: (a) `FinishHostWrite` takes the mark "neighbour" (`unproven`) off every page of its range, also when it opened the page itself, after waiting for openings under way (`NoteWrittenNeighbour`): a fault may have opened the page between the look and the write.
  (b) The look without the lock reads the state of a page first, then `opening`, then `unproven` (`OpenedAsNeighbour`). A fault sets them in the order opening, state, neighbour, and clears `opening` last.
  (c) A hash that decides whether a page is sent has to belong to the bytes the card got. Where it is taken later, everything that can write without a fault has to undo it.
  Tests: `testALandingBetweenTheCopyAndTheHash` (the exact order), `testEveryLandingReachesTheCard` (4,000 reads beside a writer and collections: 149 to 176 lost before, none after) in `UnifiedHostWrites.cpp`.
- **I151. A finished draw record is filled again, and a builder without a spare item frees finished ones itself.** Symptom (Astro Bot, 30 Dec): one flight in seven at 22.1 instead of 19.3 ms, with 2.5 GB more memory. Eight builders made 400,000 records a second with 20 to 40 allocations each, one thread (`rc item reaper`) freed them. At its limit it fell behind; records that wait leave the processor's cache and take twice as long to free, so it never caught up: 48,600 finished records waited, their packs held all chunks for constants, and the recorder had to place 270,000 constants a second itself.
  Rule: (a) `TakeRecord` hands out a used record with the room of its lists, `Replay` fills it in place: `Renew` sets every field back, the capture (`captureRoom`) is used again only if nobody else holds it. A new field of `ResolvedDraw`, `ResolvedStage` or `StageProgram` has to be set in `Renew` or `Replay`, otherwise the draw before shines through.
  (b) The last reader lets go of images, tables, state and plan (`LetGo`) and gives the record back. Never guess from a number of owners who they are.
  (c) Finished items wait in one list (`KeepFinished`). A builder without a spare item takes a handful from there and empties them itself before it makes new ones, so the memory cannot grow while finished items wait.
  Measured: Stray, switched inside one run, 0.14 ms a frame less (error 0.04). Astro Bot: `rc item reaper` 1.9 instead of 8.0 to 8.7 ms a frame, 66 chunks always free. The first version kept records in a ring and took "two owners" for "nobody reads it": with a full ring the second owner is a reader, its record was emptied under it and Stray crashed. So the owners are counted by `shared_ptr` itself; its counter lives in the record (`OwnersRoom`), and the record goes back when the last owner is gone, whoever that is.
  Tests: `testARecordIsFilledAgain` (a used record against a new one, field by field), `testARecordComesBackWithItsLastReader`, `testARecordBelongsToOneDraw` (240,000 records, four builders, two readers), `testRefilledWords` (`UnifiedReplay.cpp`), `testFinishedItemsAreUsedBeforeNewOnes` (`UnifiedRecordQueue.cpp`).
- **I152. Announcing a target is no write of the card.** Symptom: pixels a draw leaves out in a new colour target, or a shader in a new image it writes, are 0 instead of what the game's memory holds. Found by `agc_driver_unified_sample_location_grid` (156 pixels, the same on an RTX 5080 and an RX 5700 XT, issue 16 of the fork); no picture fault in a game is tied to it.
  Cause: the builder notes every new target in `Events::GpuWrites` before the recorder makes its record (`noteTargetWrites`, owner `TargetOwner`). The recorder then asked whether the card had ever written there, found that very note, and every new target started cleared.
  Rule: (a) Ask through `writtenByCard`. Notes of `TargetOwner` don't count; the writes themselves are noted under their record (`noteDrawWritten`, `noteStorageWrites`, depth without an owner). A new way for the card to write an image has to note it there, otherwise the next target at that address is filled from old memory.
  (b) The answer is exact (`ChangedSincePrecise`), not per 64 KiB: a small target beside another one keeps its memory.
  (c) Where the card did write before, a target of another shape still starts cleared.
  Measured: 007's cutscene and Astro Bot's flight clear as many new targets as before (365,000 and 131,000 in a run, 349,000 and 129,000 before), and their pictures are right. Where the card has written before, nothing changes.
  Test: `agc_driver_unified_sample_location_grid`, unchanged; it had failed since 27 Dec.
- **I153. Pages open and close side by side, but never two changes of the same 64 KiB at once.** No picture fault behind it. Every opening after a write of the game and every closing of a collection went through the one lock of `WindowsMappings`, and Windows' own call ran under it. In 007 an opening took 8.6 us, 1.4 of them Windows; in Stray 3.8 and 1.1.
  Rule: (a) `TrackProtect` takes the lock shared. Whatever changes the mappings themselves takes it alone, as before; so no view goes away under a protection call.
  (b) `BlockHold` locks the 64 KiB blocks of the range, in ascending order. Without it an opening and a closing of the same page could pass each other: the caps say "open", Windows has the page closed, the next opening is skipped as needless, and the game faults on that page for ever.
  (c) The caps live in a bit table (`PageCaps`), two bits a page, changed by atomic operations. Blocks beside each other share a word, so a cap is never written by storing the whole word.
  (d) `CoreWatchReset` gives its "no" under the shared lock. It was asked 11,000 to 14,000 times a second for memory that can't be watched, each time alone.
  (e) Writes the driver or the kernel library reports (`BeginHostWrite`) still take the lock alone. A long hold of the shared lock keeps them waiting, so nothing but the protection call belongs under it.
  Measured: an opening takes 2.0 instead of 3.8 us in Stray and 3.1 instead of 8.6 in 007. In 007, switched every 8 frames inside two runs, a frame is 0.23 ms shorter (error 0.08) and the record thread works 0.34 ms less (error 0.08). In Stray 0.07 ms (error 0.05), not clear: the waits were not on its critical path. The switch test ran before (c) and (d) were in.
  Tests: `windows_write_watch` (`CheckCoreCapsSideBySide`: four threads open and close the same six pages; without the block locks about 480 of 48,000 looks find a page protected otherwise than its cap says), `agc_unified_page_caps` (the bit table against a plain list, and neighbours side by side).
- **I154. The builder looks for sleeping memory, and a counter says whether its answer still holds.** No picture fault behind it. Before every operation that reads through addresses, the recorder went through all named ranges (100 on average in 007) and searched the captured words and the constants for pointers into sleeping memory (I68). It hardly ever found any: 495 searches a frame, 0.8 ms, of which 0.02 woke something.
  Rule: (a) `PageTable::SleepChanges` counts every page that falls asleep and every half region collections begin to leave alone, after the mark is set. `SleepGeneration` is not enough for this: it counts only the first sleeper of a half, and a named range is asked page by page.
  (b) `WakeAhead` reads the counter first, then looks, wakes what it finds, and keeps the number in the record (`AwakeAnswer`). If a later page falls asleep, the number differs and the recorder looks itself. What wakes up in between does no harm.
  (c) The builder gives no answer if the lock of the collection is taken, if a pointer leads near sleeping memory, or if a read can't be copied. Keeping such memory awake for good (I68 (g)) stays with the recorder, so the same halves are kept awake as before.
  (d) Reads the card still has results for may change until the recorder gets there. Up to four of them are handed over (`Left`), and the recorder looks into just those.
  (e) A record that is copied or filled again starts without an answer. An answer of another operation would hide its sleepers.
  (f) Only plans the recorder has asked about are searched (`Plan::sleepersAsked`). Searching for all 3,000 draws of a frame cost the builders 4 ms.
  Switched inside one run: 007 0.20 ms a frame less (error 0.05, four runs), record thread 0.21 less; Stray's record thread 0.33 and 0.45 less, its frame unchanged. One answer in 16 was compared with the recorder's own search: 260,000 in both games, none differed.
  Counter: `[recode-draw-chain]`, "looked for sleeping memory". Tests: `agc_unified_draw_chain` (`testPointersIntoSleepingMemory`: a pointer at every place of a read, a second sleeper in the same half, copies and records filled again).
- **I155. Nobody makes a page writable before the thread that opens it has the old contents.** Symptom: a word the game wrote never reaches the card and stays wrong there until it is written again. Found when `agc_unified_gpu_owned` failed once in a full test round; no picture fault is tied to it. The gap came when pages of both sides began to open without the core's lock (`fc5e20386e`, 30 Dec); since openings run side by side (I153) it shows more often.
  Cause: the first writer of a closed page marks it as open, copies the old contents and only then opens it in Windows. A second writer of the same page waited for 4,096 turns (18 us), then went the slow way, found the page marked as open and opened it itself. If the first writer was held up in between, the copy already had the second writer's word in it, and the comparison took that word for an old one.
  Rule: (a) Whoever makes a page writable that is already marked as open waits first until nobody is opening it (`AwaitOpenings`). That holds for the slow way of a write fault, for a collection that finds a page open again (`reopenRacedDirty`), and for a host write (`PrepareHostWrite`), whose data Windows stores without a fault.
  (b) The wait ends after 100 ms (`OpeningPatience`), not after a number of turns: an opener the processor took away for a while needs that long. It must end, because on Linux the exception handler of a game (`sceKernelRaiseException`) starts anywhere, also between the mark and the end of an opening, and the one who waits may be the one who lets the stopped thread go on. Only `settle` waits without an end: a collection that closes a page under its opener would lose every later write there.
  (c) Between its mark and its end an opener takes no lock that somebody holds while waiting for it. Whoever adds a step to an opening has to keep it so.
  (d) A fault of a unit test that comes once in many runs is repeated in several processes at once before it is called a chance: alone the test passed 80 times, in six processes three failed within ten rounds.
  Tests: `agc_unified_gpu_owned` (`testNobodyOvertakesAnOpening`: the test itself is the thread that opens the page, while another one writes there or prepares a host write; both cases failed every time without the waits. An opener that never ends must not hold them up).
- **I156. A pass into a linear target starts from what the game stored there.** Symptom: SuperTuxKart (PPSA69421) is far too bright in a race, and brighter with every frame. It clears its two light images (1920x1080, R11G11B10, linear) with the processor before each frame and adds the lights with blending.
  Cause: a target the card had drawn (`gpuNewer`) was used again without asking whether its memory had been written since, so each frame added its light to the one before. Depth has asked since I55, a hand-over to another shape always did.
  Rule: (a) Whoever starts a pass into a held linear target calls `takeTargetWrites`. It takes the CPU writes of the memory first, for the reason given in I55 (b): a write from before the last draw that is found later would throw the drawing away.
  (b) It decides per 64 KiB: blocks the CPU wrote after the last draw come from memory, the others keep what the card drew. The standard core does the same.
  (c) Comparing contents cannot replace the notes of the write faults. The card's result never went to guest memory, so the game stores zeros over zeros and the pages look unchanged; and one fault opens up to 16 pages, of which only the first is known to be written.
  (d) Pages under such a target close at every collection (`PageTable::MarkDrawn`), however often they are written. A page that stays open for its writer takes no fault, so the clear of its block goes unseen: the block was written back to memory each frame instead, and SuperTuxKart lost 14 % of its frame rate to that and to the faults on the pages it marked as shared. The mark ends when the record is retired.
  (e) Not covered: a tiled target the CPU writes, and a target that is only read after the CPU wrote it, with no draw between.
  Counter: "CPU writes over drawn linear targets taken" in the `[recode-record]` report. Test: `agc_driver_unified_target_rewrites` (needs a GPU: the same bytes, other bytes, one block, no store, and two passes in a frame) and `agc_unified_page_table` (`testDrawnPagesCloseAtEveryConsume`).

**Checking a change against these rules**

1. `ctest -R "^agc_unified|Srt"`.
2. A cabin recording: `scripts\cutscene-record.ps1` with `-From 62 -Seconds 112`, then
   `scripts\flickscore.py -s 5 -t 32` against the last good run. One run varies, so also look at the
   worst frames.
3. For ordering, lifetime, layout or barrier changes: a run under Vulkan synchronization validation,
   compared with the same run on the previous driver, and repeated full-length runs with no device
   loss.

## 4. Architecture: the core as built

### 4.1 Threads and stages

```
game threads --submit (copy only)--> lane, one per queue
   lane: decode -> structural key
            draws      --16 at a time--> builders (plan replayed, or resolve and capture) --+
            dispatches --plan replayed on the lane, else--> builders ----------------------+--> commit, in order
   rc record: one thread, all queues, guest order, a core of its own
   rc encoder (Vulkan calls) -> GPU -> completion -> host copy (landings) -> release of labels and flips
```

| Stage | Thread | Does |
|---|---|---|
| Submit | game thread | Copies the submission and its register lists. |
| Lane | `rc lane`, one per queue | Decode, structural key, read lists, replay, the consume of dirty memory. |
| Builders | `rc builder`, a pool | Replay of plans; without a plan the capture, the program build and the whole resolve (I118); texture tables; memory and pipelines ahead of the recorder (I65); the handover in order (I147). |
| Record | `rc record` | Barriers, images, passes, descriptor sets, draws and dispatches. |
| Encoder | `rc encoder` | Makes the Vulkan calls the recorder queued. |
| Host copy | host copy thread | Lands GPU results in guest memory, then labels and flips are released. |

### 4.2 Replay

A game's frame is nearly the same program every frame with new data. The lane hashes an operation without its data
words; a plan with that key is replayed if its key words still match. The recorder keeps plans of its own for the
decisions it made (`APS5_RECODE_RECORD_REPLAY`), and draws that repeat the draw before them take a short path
(`APS5_RECODE_DRAW_CHAIN`). Words the GPU wrote never enter a key.

### 4.3 Memory

- **CPU to GPU.** Write faults open pages; the lane consumes the dirty set when it starts a submission, and uploads
  go in stream order. Private pages use the Windows write watch instead of faults where they can.
- **GPU to CPU.** Results stay in the mirror and land when the CPU reads the page, or ahead of the fence that
  vouches for them when the CPU read them after that fence before.
- **Page states:** `Untracked`, `CpuClean`, `CpuDirty`, `GpuOwned`, `Reserved`, `Arming`.
- Constants the CPU can locate are copied into a ring for each operation; everything else is read from the mirror.

### 4.4 Images

One record per shape of a guest range; content is handed over when a new shape reads it. An image that was replaced
is saved to memory only for a reader, only the blocks it needs, and in place (I33). Compression data (DCC, HTILE,
CMASK) is read for its clears and otherwise derived.

Layered depth arrays are gathered from the depth records of their layers. Which record feeds which layer is kept in a
list (`GatherPlan`) that holds plain pointers, so every change of the depth records or of the arrays must clear it under
the same lock (`invalidateExtentsLocked`). The arrays are looked at again only after one of their
layers changed: whatever makes a record's content newer or drawn for the first time has to go through `DepthRecord::bumpSerial`.
GTA 5 writes colour over its shadow maps every frame, so 8 records and 4 arrays go and come back each time; the arrays' images are used again like
the records' own (`keepSpareDepthArray`: only from the destructor, so the GPU is done with them, and the new array starts empty). Test:
`recode_image_round_trip` (`testDepthArraysFollowTheirLayers`).

### 4.5 Descriptors and addresses

One global heap for images and samplers. Texture tables become tables of slots, versioned by the game's update
lists. The constants a shader uses to find descriptors are worked out on the CPU before it runs; what cannot be
worked out is a read by address through the mirror, whose missing pages read zero (I44).

A game may list the same textures in another order for every pass (Age of Mythology: 17,000 entries, about 7 orders a
frame). The bound images and the element index then move with the entries (`ElementIndex::Follow`) and only new entries
are bound. References are moved, not dropped: what is left over still goes through the delayed release.

### 4.6 Shaders and pipelines

Upstream's recompiler with a disk cache in the game folder, one folder per version of the compiler sources. After a
change there, the first run of every game builds its shaders again. Very large shaders have their helpers merged, and
each merged build is checked for a driver fault (I36).

### 4.7 Completions

Labels, end-of-pipe events and flips are released in stream order after the GPU work before them has finished and
landed. Flips are released when they are recorded; the presenter copies the picture after everything recorded so
far.

### 4.8 Hardware features

Probed once at start, on when supported, each with a fallback and an off switch: write watch, mapped video memory for
small rings, AVX2 scans, pipeline libraries, optimal layouts for compressed colour and depth. Measured on NVIDIA and
Zen 5 only.

## 5. Decisions still in force

1. A device mirror for computed addresses and GPU-written words, not a GPU page table.
2. Completions are released after the results before them have landed.
3. No core-wide lock in a guest fault, and no emulator thread spins while idle.
4. One image record per shape, one current, parked and revived (user, 2026-11-29).
5. Uploads are taken on the lane, not in the guest's submit call (user, 2026-11-29).
6. Texture tables are versioned by the game's own update lists, not found by comparing contents.
7. Independent compute overlaps on the GPU, on by default (user, 2026-12-26, I28). A second compute queue is still open and
   the user's decision.
8. Every timing carries the render size: titles change it with the GPU time they measure.

## 6. What is built next

### 6.0 Order (user, 27 Dec)

1. The user runs `run-benchmark.bat` in each game folder at that game's heaviest section. The report lists every thread's
   time per frame for the heaviest ten seconds.
2. The largest cost shared by the games is worked on first, not one game's.
3. Done: images unused for long are released when video memory is low (I45). Then the rest of 6.1.

Measured 27 Dec, the thread that limits each game: recorder in GTA 5 (18.7 ms a frame at the heavy spot after gather
plans, 52 to 73 ms before), recorder in Age of Mythology (22 to 26 ms after moving table entries, about 40 ms before),
recorder and lane 0 together in Astro Bot's flight into Sky Garden (about 68 ms each, 13 fps), the game's own render
thread in 007 (37 ms frames), stages that run one after another in Stray (33 to 37 ms).

Later on 27 Dec: Age of Mythology 17.2 ms, Astro Bot's flight 37 to 41 ms with the recorder at 38. That recorder is the largest cost of
all games; its plan is 6.2.

### 6.0.1 Known minor faults (parked by the user)

- **Age of Mythology, loading screen:** single frames show the map without the players' panel, or black. The game flips
  first and then draws the panel into the same buffer; the console shows a buffer from the next refresh on and reads it
  live, the core shows a finished copy at once. Fix when wanted: hold a flip for at most one refresh, only while the game
  was seen drawing into a buffer after its flip. Place: `Runner::releaseFlip` in `RecordLoop/Items.cpp`.
- **Age of Mythology, in-game:** the building bar flickers lightly (reported 27 Dec, not known since when, not looked into).
- **Astro Bot:** the cape is missing for single frames.
- **Stray:** the background is slightly brighter than the reference. Beside one hanging vine a thin dark streak shows from some
  camera angles (seen with drivers from before the direct open too).
- **007, cutscene on land (reported 28 Dec, about 14:00, driver `a737d3c790`):** at "Base: I need a status. This is base. Report back." the face of the man with the
  earpiece is almost black, while his hand, jacket and hair beside it are lit. Not looked into; not known whether older drivers show it too.
  Picture: `Recode/refs/007/face-black-20261228.png`.
- **Age of Mythology, "detailed" graphics mode (reported 28 Dec): the graphics card is lost within seconds of the first terrain drawn that way, or the vertices are all over
  the screen.** In the released driver too, so old. Reproduced 6 times in 7 runs, 30 s after the start, by setting `lastselectedconsolegraphicspreset` to 1 in the save
  (`work/mouse/detailed.sh`). Without tessellation it ran (the switch for it is gone). NVIDIA's crash file (`APS5_DUMP_DEVICE_FAULT`, the first 56 bytes cut off, then
  `nv-aftermath-format -j`) names a tessellation evaluation shader, always at instruction 0x10f20, reading address 0: program `18265e1abf73e551`, module `1844bf7ff0ed78b1`.
  The address is in a helper function for reads through the page table, not in the reads of constants: all pointers we hand over are right
  in the first 12 draws, on the short path and off it. In the vertex half (`Local`) constant pointer 2 (816 bytes) and what hangs on it are 0. Next: test again after the merge of
  upstream; then compare the compiled code with I36 (a spill read before it is written) and look at that null pointer.
- **007, one GPU hang (27 Dec 08:16, cutscene at 107 s), cause unknown:** a shader ran forever, no bad address, with the first
  build of I25 (l) and (m). Not seen again in about 30 runs since, 22 of them only to look for it. If it comes back: repeat with
  `APS5_GPU_CHECKPOINTS=1`, then with `APS5_RECODE_DRAW_CHAIN=0`.
- **Test `agc_driver_buffer_descriptor_differential` (29 Dec): NVIDIA's driver (617.42) replaces the compiled code of one buffer-write shader in the middle of a run by a wrong one.** Also in boykopovar's
  untouched code. Passing and failing runs hand the driver the same 1,484 modules, every compute pipeline is created once, and the wrong cases are one unbroken stretch that ends with the next shader: one
  word of `buffer_store_dwordx4` or `buffer_store_format_xyzw` keeps an older value. It comes when the machine is busy, 30 quiet runs passed. The test prints at most 64 differences, so their number says
  nothing. Not ours, but a candidate for picture faults that come and go (compare I36). To do: find the pattern of the store and avoid it in the shared compiler.

### 6.1 Constant 60 fps in the 007 cutscene (current plan, 26 Dec)

User, 26 Dec: "Examine the architecture of both CPU/GPU in the core and come up with a plan to soundly
reach constant 60fps even it parts need a rewrite." Constant means the cabin shot and the cuts too.
Work on `experimental` only, local; stability first (3.1 stays in force, every step has an off switch).

**What changes in the design**

1. *Push, do not ask.* Whoever changes shared state hands on the list of changes; nobody walks a
   table, a page range or an image list to find out that nothing changed.
2. *No work per draw that is larger than what changed.*
3. *Stages only feed forward.* A stage never waits for a later one except on a full queue, and never
   for a lock another stage holds for longer than a few writes.
4. *The GPU gets the game's jobs and the game's waits.* Our own jobs are removed, grouped, or moved
   to another queue.

```
lane (decode, plans, table versions) -> record A (decides, in order)
   -> record B (several workers, each takes the next chunk and writes it into its own command buffer)
   -> submit in chunk order -> GPU
```

**Budgets.** The design point is the cabin; every row must fit into 16.7 ms with room.

| Stage | Late now | Cabin now | Target | Step |
|---|---|---|---|---|
| Lane 0, own work | 13.7 | about 20 | 12 | S1, S4 |
| Builders, all together | 71 | 100 | 25 | S1 |
| Recorder, one thread | 23.5 | 33.4 | A 12, each B worker 12 | S0, S1, S2 |
| Encoder (Vulkan calls) | 10.7 | 14.5 | part of the B workers | S2 |
| GPU | 20.5 to 22 | 23.2 | 13 | S0, S3 |
| CPU of all threads | 183 to 223 | 293 | 130, cabin 160 | S1, S2, S4 |
| Worst frame at a cut | 280 to 320 | | 33 | S5 |

Numbers below that are not in a table of 2.2 are estimates from the measured share of the part.

**S0. Images are saved only when something reads them, and in place.**
- (a) Only the 64 KiB blocks a reader, writer or new image overlaps are written back; the rest of the
  old image stays pending and is usually dropped later (`flushPendingGhostAt` writes all of it today).
- (b) No round trip: `SurfaceDetiler::WriteBackRanges` converts straight into the mirror and touches
  only the live blocks, as `WriteBack` does for whole images (rule I33).
- (c) Shaders whose memory reads cannot be named (`shaderUnattributedBdaAccess`) save every pending
  image, a third of the volume. Name the reads, or show that they cannot reach image memory.
- (d) A target or storage image that its first use overwrites completely is neither loaded nor saved
  for: clears by draw, HTILE and DCC clears, dispatches that write every texel.
- Expect GPU -2 to -4 ms and recorder -1 to -2 ms. Proof: `[recode-ghosts]` MiB a frame, a test per rule,
  the clip checks of 3.1. Risk: a picture fault where a skipped save was needed, so (d) needs a proof
  from the shader and the state, never a guess from earlier frames.

Result of S0 (26 Dec, `we-b1` and `we-b2` against `we-a1`): the block-wise write-back in place gives GPU -1.0 ms;
frame and recorder time are unchanged. The part for shaders with unknown reads is not built: a throwaway build that
skipped those saves altogether gave only another -0.6 ms of GPU time and nothing on the recorder. What those shaders
read, should it matter later: the two hull shaders a 512-byte descriptor table at the address in user-data words 16
and 17; `2ccecbee6b7cb4fd` and its kin buffers named by descriptors in a small known buffer; `0dd3eb546779cc97`
buffers named by the table at `0x3f00000000`, which the GPU writes. Targets that are fully overwritten were already
started cleared.

**S1. Texture tables once per version.** In work, and before S2 again. Reason, measured 26 Dec with `wk-a1` (1.9 cores of extra
load beside the game, never a timing): each ms of other CPU work costs the recorder about 0.05 ms, so taking most of the
builders' 71 ms away should give it about 2 ms, without a new race.

What the builders do (71 ms a frame late): image table snapshots 17.8, `TableResolutions::FindPrepared` 23.5 (9.9 of it waiting for a
lock, not work), the rest of the shader captures about 25, kernel time 6.

What was found (`wl-r1`, `wl-t1`):
- One table, 592 KiB at `0x3f00000000`, read by two kinds of column (records from offset 0 and from offset 0x200). It is read in
  full 30 to 50 times a frame, though only 1.5 to 2 versions a frame are new and each changes 11 to 26 records.
- The version check could never succeed for the second kind: its stamp was taken over the whole buffer and compared over the part
  the records use. So an unchanged table was read and compared every time (I34).
- A new version was rebuilt by several builders at once.

Steps:
- (a) done (`5eea445e1b`; `wm-p1`: reading columns 17.8 -> about 5 ms of builder work a frame, all builders about 61 -> 50): stamp exactly the range that is read (I34); builders that meet the same new version wait for the one building it, at most 2 ms;
  reads inside a shared table block are served from it instead of copying the block out;
- (b) done (`c4bb87bd43`, I35): `PatchImageTables` (about 16 patches a frame at 0.45 ms, 29 changed entries of 12,700). Two versions are compared once
  for all shaders (`TableDiff`), known images are found by a mark instead of a search through all elements, freed records are used again,
  a second compare that only fed a counter is gone. The copy of the resolved table (about 1 MB) stays;
- (c) `FindPrepared`: no thread waits for another table's patch; content compares become pointer compares;
- (d) kernel time of the builders: `HostAllocator` now keeps blocks up to 4 MiB (was 1 MiB); allocation is otherwise spread thin
  (3.6 ms, largest caller 0.6).

Resolved tables are 92 % distinct between shaders, so sharing those gains nothing.

Result, one run (`we-c6`, 26 Dec, accepted) against `we-a1`, for S0, (a), (b) and the allocator together: p50 23.47 -> 21.22 ms,
frame 28.20 -> 26.77, recorder 26.48 -> 25.08, GPU 21.50 -> 20.16, cabin 36.4 -> 33.1; 99th percentile 40.2 -> 38.3 is inside the spread.
How much each part gives was not measured. (c) is open: threads still wait for each other's patches.

Record thread after S1 (profile `wn-p1`, 23.5 ms of work a frame, late): whole draws 9.3, dispatches 7.9, chained draws 2.9; no function
above 0.9 ms by itself. Two findings of 26 Dec: vertex inputs looked their allocation up behind a process-wide lock after every map or
unmap (0.66 ms; now `AllocationRanges`, accepted run `we-c7`: p50 21.22 to 20.61, frame 26.31 to 25.27, recorder within the spread);
and a short path for repeated dispatches is not worth building: 75 direct repeats a frame cost 0.5 ms and 150 indirect ones about 1.3,
nearly all with images that change each time. The time is in about 290 different dispatches a frame, 6.4 ms.

**S2. The recorder in two stages: closed on 26 Dec (built for dispatches, no gain).** The second half of every dispatch that could go
(about 285 a frame) ran on a second thread, `rc second`. One run each against `we-c7` (p50 20.61, recorder 24.47):

| Run | p50 | Recorder |
|---|---|---|
| `wr-a2`, on | 22.98 | 26.76 |
| `wq-d3`, on, second thread kept awake on a core of its own | 22.28 | 27.36 |
| `wq-d2`, on, kept awake on the record thread's own core | 26.34 | 30.23 |
| `wq-d4`, same library, switched off | 21.46 | 26.36 |

- `wq-d4` is no evidence that the rewritten code costs anything: `we-c8`, the accepted library run again half an hour later, was just as slow (p50 21.35, recorder 26.69) because other programs were busy. Against that run the split off is level, and on it is 0.9 to 1.6 ms worse at p50 and no better in the recorder. The gain hoped for is still missing.
- The two threads rarely overlap: after a dispatch mostly a draw follows, which had to wait. 1.8 ms of work moved, 1.5 ms of waiting came back.
- Work on another core takes 40 % longer (6.8 against 4.8 us a dispatch) because the data sits in the first core's cache; waking costs 0.35 us.
- The best case for all kinds of operation was 2 to 3 ms of the 8 needed, and draws are the riskier part. The first run (`wr-a1`) froze: the record
  thread waited for the second while it held the depth lock. That was fixed, but it shows what the design costs in stability.
- Code kept outside the repository: `Recode/work/s2/split/second-half.patch` (on `f18ba63599`). Look at it again only with a design in which
  the second thread shares almost no data with the first.
- Record-replay plans stay on: `wp-a1` (off) against `vx-c1`: recorder 22.56 to 24.36 ms, 99th percentile 33.95 to 41.06.

**S3. GPU: the game's jobs and waits only.** In the measured order of the table in 2.2:
- (a) overlap of independent compute (built, I28; on by default since 26 Dec, the user's decision). Three clean 330 s runs of 007 without a device loss
  (the last, `long-ux1`, with the new default),
  Astro Bot clean but only on its title screen. Switched every 32 frames inside one run (`ab-o1`): GPU -1.03 ms (error 0.11) from 75 s on,
  -0.64 (0.17) before, recorder -0.06 (0.15). The recorder does not get slower: the +1 ms of `we-o1` against `we-c7` was the difference between two runs;
- (b) what is left of our copies after S0: grouped before a pass or dispatch group, or on the transfer
  queue (detected at run time, fallback is the main queue);
- (c) tiling conversions and indirect-argument checks grouped and moved ahead of the group;
- (d) one plain barrier per wait of the game instead of a list per resource;
- (e) shader constants through uniform buffers (measure on a frozen frame first);
- (f) a second compute queue, last, only if still needed (the user's decision).

**S4. Lane 0 and the CPU total.** `commitJob` and `finishBuiltDraw` (26 % of lane 0) to the commit thread,
pooled memory instead of allocation, `rc ahead` without repeated looks.
The cabin decides here: 293 ms of CPU a frame today against about 160 that eight cores can give
(estimate: 60 % of 16 hardware threads for 16.7 ms).

**S5. Cuts and first use.** First pipeline builds, first texture uploads and first table builds leave the
recorder: pipelines from a stored list at load time, textures from the lane's 24 ms of lead on the
transfer queue. Target: no frame above 33 ms in the scene, 99 % under 20 ms.

**S6.** Second long run, the other titles.

**Where it stands without filming and crash markers (26 Dec, `bare-x1`, compute overlap on).** Every timed run films the screen and writes
GPU checkpoints; a player has neither. The run used a profile-guided build, which is closed since (section 7): a normal build's recorder takes
about 2 ms more. Median 17.9 ms. Frame / recorder / GPU by shot:

| 40-50 s | 50-60 s | cabin | 70-80 s | 80-90 s | 90-100 s |
|---|---|---|---|---|---|
| 19.7 / 18.8 / 15.1 | 20.5 / 19.4 / 15.6 | 30.1 / 28.7 / 18.6 | 24.9 / 24.3 / 17.4 | 20.3 / 19.9 / 15.9 | 20.1 / 19.3 / 17.2 |

The GPU is at its target outside the cabin, so the rest of S3 waits. The recorder is the only limit: about -3 ms in normal shots, -8 at 70 to 80 s, -12 in the cabin.

**How to test (26 Dec).** Two runs of one library differ by up to 1.8 ms on the recorder (`we-c7`, `we-c8`), so single runs cannot show effects below that.
Small changes are switched every few frames inside one run (`work/ab/ab_common.py`, read with `scripts/abread.py`): error 0.1 to 0.2 ms from one run. Count a result only
above three times its error, and confirm one that was picked out of several. Closed ideas that were judged by single runs may be tested again this way.
Tested so: a whole core kept free for the record thread, -0.17 ms (error 0.17), closed.

**Order (changed 26 Dec; user: "Don't be afraid to go a different direction").** S0 and S1 are done, S2 is closed, the GPU is close to its target. Now less work a
frame on the record thread, in steps proven by the switch test; then S4 and S5. Each step: unit tests, a switch test, magenta check, a long run per batch that could affect stability.

**How sure.** Without S2 nothing measured yet brings the record thread (24.5 ms) to 16.7 ms;
the GPU parts are measured on a frozen frame. The cabin needs all steps and has little room; if the CPU total there stays above about 175 ms it
lands at 45 to 55 fps, and the plan is revised then.

**Not part of the plan:** a lower output resolution, generated frames, skipped work, per-title patches.

### 6.2 The recorder overhaul: 60 fps with one recorder thread (plan, 27 Dec)

User, 27 Dec: "We're very limited on one thread. Create a plan/overhaul of that thread if needed that could reach 60fps. If you believe
1 thread can reach the goal with enough work keep going." and "Don't forget there's still CPU architecure that may be of use when planning."

**Where the time goes now.** Astro Bot, flight into Sky Garden, the most expensive scene of all games: 40 ms a frame, all of it on `rc record`
(run `20261227-133551`, tool `work/ab/classes.py`). "Setup" means pipeline, descriptor sets and image slots of a draw.

| Operation | a frame | us each | ms a frame |
|---|---|---|---|
| draw with the setup of the draw before it | 3,793 | 2.8 | 10.7 |
| draw that opens a setup on the short path | 839 | 10.6 | 8.9 |
| draw on the long path inside a pass | 401 | 17 | 6.8 |
| draw that begins a pass | 135 | 32 | 4.3 |
| dispatch | 269 | 11.6 | 3.1 |
| draw back on a setup still held | 709 | 3.5 | 2.5 |
| copies, labels, markers, waits, flip | 2,381 | 1.0 | 2.5 |
| waiting | | | 1.2 |

**What was measured about it**
- *The same setups come back.* Of 839 opened setups a frame, 838 were opened before (308 in the same frame, 381 in the frame before, the rest
  earlier), 99.9 % with exactly the same images. All that finding and checking (13 images each) is repeated work.
- *Two thirds of the time is waiting for memory.* 1.4 instructions a cycle at 5.1 GHz, about 24 of 35.5 ms beyond what the work itself needs. The
  thread touches too much memory too thinly, it does not compute too much.
- *Saved work gives back only part of what it is counted for.* Dropping 3,877 cheap draws (11 ms by the table) gave 6.2 ms (error 0.7). Every
  target below is counted time; expect half to two thirds of it until it is measured.
- *Grouping equal draws gives nothing* (-0.11 ms, error 0.14), and draws finished by the builder threads can give 6.4 ms at most. Neither is the way in.
- *Where the cycles go* (`scripts/zen5.py`, run `20261227-142835` and the two after it): 29 % working, 59 % waiting for data (23 of 40 ms),
  11 % without code to run (320 million instruction lines a second come from L2). Lane 0, `rc ahead` and `rc commit` look the same (46, 61 and 55 % waiting).
- *What is waited for:* 541,000 cache lines a frame from main memory. Two thirds of them are copied in order, which is cheap; about 200,000, 26 for
  each operation, lie scattered. 313,000 walks through the page tables a frame come on top: too many separate pages. No function stands out,
  hundreds take a little each. So the data has to lie together; tuning single functions will not do it.
- *Asking and building everything a second time costs only 1.4 ms* (error 0.17): the work is cheap once its data is in the cache.

| Step of the short path, 5,350 draws a frame | ms a frame |
|---|---|
| a draw that follows: ask about its memory (1.8), its constants (1.8), compare with the setup (1.7) | 5.3 |
| build its words: copy constants (2.9), copy words (0.4), place addresses and slots (0.8), rest (0.6) | 4.7 |
| emit | 1.5 |
| note what it wrote, once per draw though the targets are the same for a whole pass | 2.0 |
| open a setup: images (2.6), rest (1.8) | 4.4 |
| take the operation from the queue, one lock each | 1.3 |

**Can one thread do it?** Probably, but only if it stops asking. It decides the same things anew for each of 6,000 draws; almost nothing changed.
The thread stays the only one that decides; what it does per draw is rebuilt around three rules:
1. *Decided once, kept until something changes.* A setup is an object that lives across passes and frames.
2. *Changes are pushed.* Whoever changes an image or a memory block marks it. The recorder looks at one small mark, never at the thing itself.
3. *Small, dense data.* What a draw needs lies together in a few cache lines and is fetched ahead; shared tables fit into the 1 MB L2 cache.

**Order (27 Dec, evening): R5 first, then R3, R1, R2, R4.** The measurements above say that the draws that merely follow are the largest group
and that their time is waiting, not deciding. A record in one piece, written by the builders, is what removes the waiting; R3 and R1 then
become small additions to it.

**Steps.** Each begins with a ceiling test (drop or skip the work inside one run, picture may be wrong) and ends with the switch test, an off
switch, a compare mode that checks the marks against the old questions, unit tests and an entry in 3.1.

| Step | What is built | Counted now | Target |
|---|---|---|---|
| R1 | **Kept setups.** Found by the number `rc ahead` already gives. Image state in one dense table: a version per image slot that every change raises (retired, rewritten, cleared, new layout, guest write under it). A kept setup compares 13 versions instead of asking 13 images | 8.9 | 2.5 |
| R2 | **The long path inside a pass** uses the same kept setups: draws that write buffers, mesh draws, reads under a render target record, changed pass state | 6.8 | 2.0 |
| R3 | **Attention map for memory.** One bit per 64 KiB block: "nothing to do here". Set by dirty pages, uploads, unsaved images, GPU writes. The 52,000 page questions a frame become a test of a 32 KiB table | in all draws, about 5 | 1 |
| R4 | **Passes and dispatches** kept the same way (targets, barriers, load operations) | 7.4 | 4.0 |
| R5 | **Draws as prepared records.** The builders write one contiguous block per draw: the memory it reads as blocks to check, its constants already copied, its final words, the few places where an address or an image slot goes in, the draw's own numbers. The recorder checks, fills in and passes on. Constants are copied early only when no wait for the CPU lies open before the draw | 13.2 | 5 |
| all | with copies, labels and waits | 40 | 15 |

**Processor side** (found at run time, every item has a fallback for AMD and Intel processors of any age)

| Item | State |
|---|---|
| Rarely used code out of the busy paths, by hand | the profile runs of 27 Dec say which lines never run there (`work/pack/coldmap.py`); 11 % of the recorder's cycles wait for code |
| A whole core for the recorder (its second hardware thread kept free) | in since 27 Dec: Astro Bot -0.9 ms a frame (two runs, errors 0.26 and 0.31), 007 and Age of Mythology nothing either way. Only with 8 cores or more; processors in a second cache domain stay open to the other threads |
| `rc ahead` on that second hardware thread, to share the L2 cache | closed: +3.8 ms, with a shorter lead +5.8 ms. A lead of 32 operations instead of 192 on any core: +0.3 ms |
| Fetching ahead (prefetch) | in (1.95 ms in Astro Bot). Each step above adds its own addresses to it |
| L2 cache as the budget | the recorder's shared tables are larger than its 1 MB L2; R1 and R3 replace them by tables of 32 to 64 KiB |
| Fewer locks and shared pointers | about 1.9 ms in locks, 0.5 ms in reference counts; kept setups are held once per batch, not image by image |
| AVX2 compares | for the version compare of R1 and the block test of R3, plain loop as fallback |
| Large pages | not possible on Windows: they need the right "lock pages in memory", which no account has by default. On Linux free to try |

**What limits after the recorder.** Lane 0 takes 23 to 25 ms and the GPU 23 to 24 ms in the same scene, so the recorder alone brings about 42 fps.
All threads together need 323 ms of processor time a frame, of which about 105 are the game's own; sixteen hardware threads give 267 ms in
16.7 ms. So the work has to shrink, not only move: builders (78 ms, 40 to 50 % of it inside Windows), `rc ahead` (23), `rc commit` (17), encoder (12).
Order after R3: lane 0, GPU (tiling conversions, uploads, the largest shaders), then the builders' time inside Windows.

**Checkpoint after R3.** If the recorder is not below 25 ms by then, one thread will not reach it by this way. The overhaul is not lost in that
case: draws whose setup and memory need nothing change no shared state, which is exactly what was missing when the recorder was split on 26 Dec
(6.1 S2). Whole groups of such draws can then go to a second thread.

**Not known yet:** how often setups come back in 007 (its render targets move every frame), Stray, GTA 5 and Age of Mythology.

### 6.3 Tidy core: unused code out, large files split (done 29 Dec)

**Rules that stay.** A switch proves a change. Once the change is accepted, the switch and the old way behind it go in the next clean-up. What stays: switches of tests and scripts, diagnostics in
use, hardware fallbacks, `APS5_RECODE_ROUTE=0`, overlapping compute work. `docs/dev/ENVIRONMENT.md` lists switches in blocks: both cores, boykopovar's core, our core; a new switch of ours goes into
the last one. Only our own code is cleaned up; his text and his switches stay as they are.

**A file that grows past about 1,000 lines is divided by job** into a folder of its name (section 8). The old file then lists the parts and includes them, so the piece stays one compiled unit and
the record thread loses no inlining. A part is code that is only moved: the check compares every word and sign of the parts with the old file and has the compiler read each part alone.
Two parts are longer because they hold one function each: `recordWithSlots` (`DrawRecorder/DrawBody.cpp`, 1,544 lines) and `bindTableImages` (`DrawRecorder/TableImages.cpp`, 1,077 lines). Dividing
those changes code and needs a timed run of its own.

**Read a function before it goes with a switch.** `StreamMemory::Demote` belonged to a path that was never on, but its first line woke sleeping pages for memory copies (I68), and no test missed it.
`work/clean/lostcalls.py` lists every call a function made before and makes no more; each one needs a reason. Code behind `#ifdef __linux__` is compiled on Linux before a push.

**What went on 29 Dec:** 532 switches with the ways behind them, about 480 functions, the comparison modes of the first steps, stream memory, the list of pipelines on disk. The commit messages name them.

### 6.4 Taking in boykopovar's main: the same steps every time

The merge of 28 Dec brought faults no test of either side knew (I86 to I93). What found them is now a fixed list; no step is left out because the one before was good.

1. Merge in a tree of its own, never in the one that is installed. Ours stays in `Unified/` or behind `#if ANYPS5_UNIFIED`, his text stays his (I82, I91).
2. Every test program builds. One that does not compile stays silent (I90).
3. `scripts/aftermerge.sh`: our code is behind the switch; the saved shaders of 007 and Astro Bot (`refs/shaders`) through the old and the new compiler: all made, all valid, none on slower lanes (I92),
   no level count of a 3D texture in a loop (I93), hardly any larger than before and no more questions for texture sizes (I97); then the installed graphics driver builds each one in a process of its own, the way our core does. A crash there names the shader.
4. All test groups for both cores. A test that fails is run on his untouched code first; only what our change broke is ours to fix.
5. 007 and Astro Bot start with an empty shader cache and run to the scene. A start with warm caches proves nothing about new shaders.
6. One timed run of each against the version before, with `work/slower/gputime.py` for the GPU time a frame. More GPU time: `work/slower/gpuprog.py` names the shaders. Only then push and install.

A fault found on the way gets a test in the repository and a rule in 3.1 before the merge goes on, so the next merge finds it by itself. New shaders of a game that showed a fault go to `refs/shaders`.

## 7. Not done, and closed ideas

**Not in this design:** GPU reads of CPU-written data straight from the mirror; completions released before the GPU
has finished; upscaling or frame generation; patches per title; a second shader compiler; one guest queue on several
host queues.

**Later:** ray tracing through ray queries instead of the translated tree walk, after the base games.

**Closed, do not repeat without new evidence** (details in the archive):

- Recorder: two threads or two halves; several threads for single draws; several threads for long rows of draws (28 Dec, built and correct:
  Astro Bot 1.0 to 2.1 ms a frame slower, 007 0.3 to 1.9 ms. Rows are only 16 to 25 draws long, because every draw on the normal path ends one,
  4.4 ms a frame went into waiting and helping, and with 11 cores busy no thread is free to help); a memory stage in front; `rc ahead` beside the recorder on one core;
  a shorter lead for `rc ahead`; copying constants once a frame (only 4 % of them repeat);
  waiting for more than one frame of collected memory with the lane itself idle (28 Dec, Stray: nothing; what helped was not collecting memory nobody reads, I68);
  whole-block replay; a short path for repeated dispatches; draw shapes; more plan coverage alone; skipping its own
  memory check; extending `rc ahead`; a longer decode queue; recording runs of equal draws as one job (built and switched
  inside one run in Astro Bot, 3,080 draws a frame took it: frame -0.10 ms, error 0.14; a draw that repeats the setup before it is
  already cheap, the expensive ones change it).
- Threads (29 Dec, switched inside one run in Astro Bot and 007): lane, committing thread, encoder and recorder at the highest priority (nothing clear, together with other changes the recorder got slower);
  our threads below normal priority (Astro Bot +1.06 ms, error 0.34); compute jobs built before waiting draws; no hold of newer work for a submission that has waited for a label.
- Lookups: Vulkan names, image records by address, a cheaper hash for image tables, "unchanged" checks for image tables,
  sharing resolved image tables or template builds, large pages, 32-bit address halves.
- Shader builds: `VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT` for a first quick version (the NVIDIA driver takes as long as without it).
- GPU: image clears, grouped clears, merged or narrowed barriers, direct image copies, skipped image unpacks, constants
  for fog and reflections, uniform control flow, merged vertex and pixel helpers.
- Builds: linker order, `-O2`, x86-64-v3, link-time optimisation, `spirv-opt -O`.
- Profile-guided builds (user, 27 Dec: "It's too system dependant and we're still heavily in development to maintain. This would also be
  build by many people on different systems so it's not a real gain."). They gave 8 to 10 % in 007. A gain has to be in the source, so that every
  build has it.
- Unsafe: taking whole pages over for the GPU without the core's lock (a write that takes over nothing may skip it, I60); skipping the hash of
  pages the CPU can still write in the same period (stale reads in 007, device losses in Astro Bot).

Ideas judged by comparing two runs may be tested again with the in-run switch: several draw chains per pass, the lock
batch, the lock wait in `NoteGpuWrite`.

## 8. Code map

Our core lives in `libs/prx/libSceAgcDriver/Unified` under `core/`. Names without a folder below are in `Unified/src`, their interface in `Unified/include` under the same name.
**A large file is a folder with one file per job.** The folder has the name of the file; only the parts of `Images.cpp` are in `SurfaceTable/`, because `.gitignore` hides every folder named `images`.
The file of the old name (`DrawRecorder.cpp`) only lists the parts and includes them, so the whole piece is still compiled as one unit: inlining is
the same as before, a part is never compiled alone, and compile definitions stay on the file of the old name. What several parts need stands in the folder's headers; what one part needs stands in
that part. `work/clean/doccheck.py` in the maintainer's work folder checks that every file, switch and function named in this document exists.

### 8.1 From the game to the lanes

| Piece | File | What it does |
|---|---|---|
| Main switch | `RouteDefaults.cpp` | `RouteOn`: our core, or with `APS5_RECODE_ROUTE=0` boykopovar's |
| Intake | `Intake.cpp`, `ConsumeTickets.hpp` | takes a submission, asks for the memory the game changed before it (or lets `rc consume` collect it, I105), gives it to its lane |
| Lanes | `Front.cpp`, `SpscRing.hpp`, `SnapshotRing.hpp` | one thread per guest queue and the ring in front of it |
| Decoder | `Decoder.cpp`, `Operation.hpp`, `PacketTable.hpp` | packets become operations; steps between the game's waits (`barrierEpoch`) |
| Conditions | `OperationGuard.hpp` | under which condition an operation runs |
| Structural keys | `StructKey.cpp` | the key of an operation without its data words |
| Table updates of the game | `TableUpdates.cpp`, `TableUpdateHistory.cpp` | which entries of a texture table a submission writes |

### 8.2 Resolving: `Resolve/` and what it uses

| Piece | File | What it does |
|---|---|---|
| Shared state | `Resolve/Shared.hpp`, `Resolve/Jobs.hpp`, `Resolve/Builders.hpp` | pending writers, jobs of the builders and their threads |
| The class | `Resolve/Resolver.hpp` | members and state of the resolver |
| Device | `Resolve/Attachment.cpp` | attaching a device, items for the record loop |
| Draws and dispatches | `Resolve/Consume.cpp`, `Resolve/Dispatches.cpp` | entry for every operation; held draws, early compute, jobs sent to builders |
| Stages | `Resolve/Stages.cpp`, `Resolve/Buffers.cpp`, `Resolve/Images.cpp` | programs, buffers and images of an operation |
| Remembered draws and jobs | `Resolve/Replays.cpp`, `LanePlans.cpp` | an operation known from the frame before keeps its plan; choosing it (I104), checking it, learning it |
| Commit in order | `Resolve/Commits.cpp`, `Resolve/Builds.cpp` | finished jobs go on in the order of the game |
| Slots by record | `Resolve/Records.cpp`, `Resolve/Report.cpp`, `Resolve/Exports.cpp` | late binding of descriptors, counters, free functions |
| Programs | `Programs/Build.cpp`, `Programs/Materialize.cpp` | decoding shader programs, capture and variant of one stage |
| Memo of captures, read lists | `Programs/CaptureMemo.cpp`, `Programs/ReadListUse.cpp` | when a capture is taken again, when a read list replaces it |
| Read lists | `ReadLists/Classify.cpp`, `ReadLists/Compile.cpp`, `ReadLists/Evaluator.hpp`, `ReadLists/Run.cpp`, `ReadLists/Graph.cpp`, `ReadLists/Store.cpp` | which words are keys, the compiled list and its evaluation, running it, building it from a plan, the store |
| Descriptors | `Heap.cpp`, `VulkanHeap.cpp`, `SlotRequests.cpp`, `SlotPatch.cpp`, `Refill.cpp`, `Templates.cpp` | the large descriptor heap, slots and their owners |
| Texture tables | `TableMirror.cpp`, `TableResolutions.cpp`, `TableChanges.cpp`, `TableColumns.cpp`, `TableUploads.cpp` | the tables of the game resolved once and kept |
| Image table on the card | `GpuImages/Keys.cpp`, `GpuImages/Primers.cpp`, `GpuImages/Directory.cpp`, `GpuImages/DirectoryBinding.cpp`, `GpuImages/DeviceTable.cpp`, `GpuImages/Census.cpp` | keys a shader looks up itself, which image stands behind each, the table in video memory |
| Early answers | `EarlyResolve.cpp`, `EarlyWitness.cpp`, `RecordAhead.cpp`, `Touches.cpp` | work done before its turn and the check that it still holds; pipelines found ahead; cache lines fetched ahead |
| Bindings of a shader | `DrawBindings.cpp`, `DrawInputs.cpp`, `DrawOffsets.cpp`, `KnownBuffers.cpp` | layout of a module, inputs, constants known by address |
| Shaders made ready early | `InterfaceHistory.cpp`, `HostWrites.cpp` | with which inputs each program was used in earlier runs, so it can be compiled when the game registers it; when prepared state is out of date |

### 8.3 Recording: `RecordLoop/` and `DrawRecorder/`

| Piece | File | What it does |
|---|---|---|
| Queues to the recorder | `RecordQueue.cpp`, `RecordState.cpp` | operations waiting to be recorded (pointers to kept items, I109), state per queue |
| Record thread | `RecordLoop/SharedThread.cpp` | the one loop over all queues, its order and its sleep |
| Runner of a queue | `RecordLoop/Runner.hpp`, `RecordLoop/Steps.cpp`, `RecordLoop/Items.cpp` | one step, parking, submitting in time; conditions and flips |
| Its work | `RecordLoop/Draws.cpp`, `RecordLoop/Stores.cpp`, `RecordLoop/Waits.cpp` | draws and dispatches; stores, copies, time stamps, interrupts; waits of the game |
| Rows and landings | `RecordLoop/Row.hpp`, `RecordLoop/LandingList.hpp`, `RecordLoop/LandingList.cpp`, `LandingBytes.hpp` | a row of draws with the small stores between them (I115); what a batch gives back to the game, in order (I114) |
| Shared state | `RecordLoop/Shared.hpp`, `RecordLoop/Labels.hpp`, `RecordLoop/Sections.hpp`, `RecordLoop/Exports.cpp` | limits, counters, labels under way, work for other threads, free functions |
| Draw recorder, the class | `DrawRecorder/Recorder.hpp` | all members and fields; small functions |
| Its headers | `DrawRecorder/Marks.hpp`, `DrawRecorder/Tables.hpp`, `DrawRecorder/Totals.hpp`, `DrawRecorder/Diagnostics.hpp`, `DrawRecorder/Sampling.hpp`, `DrawRecorder/Inputs.hpp`, `DrawRecorder/Pipelines.hpp` | hang marks and fault tokens, kept tables, counters, dumps, sampled image memos, draw inputs, pipeline jobs |
| Entry | `DrawRecorder/Operations.cpp`, `DrawRecorder/Exports.cpp`, `DrawRecorder/Attachment.cpp` | one operation at a time, free functions, attaching and leaving a device |
| Full path of a draw | `DrawRecorder/Draws.cpp`, `DrawRecorder/DrawBody.cpp` | `record`, `recordWithSlots`, notes of drawn targets |
| Short path of draws | `DrawRecorder/ChainSetups.cpp`, `DrawRecorder/ChainInputs.cpp`, `DrawRecorder/ChainRuns.cpp`, `DrawRecorder/ChainChecks.cpp`, `DrawRecorder/PassStarts.cpp`, `DrawRecorder/Packs.cpp`, `DrawChain.cpp`, `DrawPacks.cpp` | setups kept open in a pass (I25), draws in a row (I62), packs from the builders (I53), self-check |
| Plans of the recorder | `DrawRecorder/Tapes.cpp`, `RecordPlans.cpp` | decisions kept from frame to frame |
| Compute jobs | `DrawRecorder/Dispatches.cpp`, `DrawRecorder/ShortDispatches.cpp` | full and short path |
| Indirect arguments | `DrawRecorder/IndirectArguments.cpp`, `IndirectArguments.cpp`, `ArgumentChecks.hpp` | copying, checking and patching arguments from memory |
| Pipelines | `DrawRecorder/DrawPipelines.cpp`, `DrawRecorder/ComputePipelines.cpp`, `BuildBudget.cpp`, `HelperMerges.cpp`, `SpillCheck.cpp` | finding and building them, how many at once, merged helper functions, the check of compiled code (I36) |
| Descriptor sets | `DrawRecorder/DescriptorSets.cpp` | layouts, pools, sets that are used again |
| Known constants | `DrawRecorder/KnownBuffers.cpp`, `DrawRecorder/AddressReads.cpp` | constants copied ahead, buffers read by address |
| Texture tables of a draw | `DrawRecorder/TableImages.cpp`, `DrawRecorder/TableMaps.cpp`, `DrawRecorder/TableStores.cpp` | binding a whole table, its map buffers, stores through tables and shader faults |
| Images | `DrawRecorder/Surfaces.cpp`, `DrawRecorder/Storage.cpp`, `DrawRecorder/Sampling.cpp`, `DrawRecorder/Targets.cpp`, `DrawRecorder/Layouts.cpp`, `DrawRecorder/Ghosts.cpp` | records and their hand-over between shapes; storage images and how a record starts; sampled images; targets of a pass; layouts; shadows of old shapes |
| Depth and compression data | `DrawRecorder/DepthRecords.cpp`, `DrawRecorder/MetadataPasses.cpp` | depth records of a draw, clear and expand passes |
| Order inside a batch | `DrawRecorder/Hazards.cpp`, `DrawRecorder/Wakes.cpp` | readers and writers of the same memory, sleeping pages woken for a read |
| Back to memory | `DrawRecorder/Landings.cpp`, `DrawRecorder/HostCopies.cpp`, `DrawRecorder/MirrorStores.cpp`, `DrawRecorder/GdsTransfers.cpp`, `GdsMemory.cpp` | what a batch wrote goes into guest memory, stores and copies in the mirror, the GDS |
| Pictures shown | `DrawRecorder/FlipRecords.cpp`, `DriverFlips.cpp` | the image behind a flip |
| Reports | `DrawRecorder/Reports.cpp`, `DrawRecorder/Captures.cpp` | the `[recode-record]` line, traces, dumps, census of image contents |
| Rows written by the encoder thread | `DrawRecorder/EncodedBlocks.cpp`, `EncodedDraws.cpp` | what the recorder sends for a row of draws, and what the encoder thread makes of it (I103) |
| Occlusion counters | `SampleFold.cpp` | adds up what the draws of a batch passed and writes the dumps the game asked for (I113) |
| Vulkan calls on their own thread | `CommandEncoder.cpp` | the encoder's ring; a command without an entry stops the recorder (I95) |
| Completions | `Releases.cpp`, `LabelTable.cpp`, `LabelImports.cpp`, `PendingRanges.cpp` | what happens when a batch is done, labels |

### 8.4 Memory

| Piece | File | What it does |
|---|---|---|
| Page states | `PageTable/Regions.cpp`, `PageTable/States.cpp`, `PageTable/Registration.cpp`, `PageTable/Queries.cpp` | the table, the state of a page, registering memory, questions without a lock |
| Changes of the game | `PageTable/Consume.cpp`, `PageTable/WriteFaults.cpp`, `PageTable/Sleeping.cpp` | collecting written pages, write faults, pages nobody reads (I68) |
| Memory the card writes | `PageTable/GpuOwned.cpp`, `PageTable/GpuWritten.cpp`, `PageTable/Watches.cpp`, `GpuWritten.cpp` | pages owned by the card, shared pages, watched pages, written ranges with their batch |
| Memory core | `MemoryCore/Setup.cpp`, `MemoryCore/Hashes.cpp`, `MemoryCore/Consume.cpp`, `MemoryCore/SharedRuns.cpp`, `MemoryCore/Faults.cpp`, `MemoryCore/HostWrites.cpp`, `MemoryCore/GpuWrites.cpp` | registering, page hashes, collecting, pages both sides write, faults, writes of the console's libraries, writes of the card |
| Written by the card, read by the game | `MemoryCoreOwned/GpuWrites.cpp`, `MemoryCoreOwned/LandedPages.cpp`, `MemoryCoreOwned/OpenPieces.cpp`, `MemoryCoreOwned/OwnedReads.cpp`, `MemoryCoreOwned/Flushes.cpp`, `MemoryCoreOwned/LandAhead.cpp`, `MemoryCoreOwned/WriteBacks.cpp`, `MemoryCoreOwned/Mutexes.cpp` | noting them, landing them, read faults, flushes, landing ahead of the read, write-backs, the core's lock |
| Read-backs ahead | `ReadbackAhead.cpp` | learns which pages the game reads after a fence |
| Protection | `Protector.cpp`, `PageHash.hpp` | page protection calls, probing |
| Notes of changes | `Events.cpp`, `PendingFilter.cpp` | who changed which memory when (I56) |
| Publishing changes | `ConsumePublishes.cpp`, `RouteMemory.cpp` | uploads on another thread, the entry points of the memory core |
| Mirror | `Residency.cpp`, `VulkanResidency.cpp`, `ResidentUploads.cpp`, `UploadScatter.cpp`, `MirrorHost.cpp`, `DataRing.cpp`, `AllocationRanges.hpp` | the sparse buffer whose offset is the guest address, its uploads, reads of it by the processor |
| Residency service | `ResidencyService/Attachment.cpp`, `ResidencyService/Serving.cpp`, `ResidencyService/ReadBacks.cpp`, `ResidencyService/Uses.cpp`, `ResidencyService/Records.cpp`, `ResidencyService/Spaces.cpp` | which memory is in the mirror, copies back, use and release, uploads in a batch, the ledger of ranges |

### 8.5 Images

| Piece | File | What it does |
|---|---|---|
| Table of image records | `SurfaceTable/Keys.cpp`, `SurfaceTable/Find.cpp`, `SurfaceTable/Creation.cpp`, `SurfaceTable/Overlaps.cpp`, `SurfaceTable/Occupancy.cpp` | key of an image, finding, making, what lies over the same memory |
| Life of a record | `SurfaceTable/Changes.cpp`, `SurfaceTable/ChangeLogs.cpp`, `SurfaceTable/Retirement.cpp`, `SurfaceTable/Burials.cpp`, `SurfaceTable/Eviction.cpp`, `SurfaceTable/Parking.cpp` | newer or older than memory, retiring, records of freed textures (I76), giving memory back, records kept for later |
| Vulkan images | `VulkanImages.cpp`, `ImagePool.cpp`, `ImageDetile.cpp`, `WriteBackParts.cpp`, `Targets.cpp`, `Ranges.cpp` | images and views, their memory, tiling both ways, targets of a draw |
| Depth records | `DepthRecords.cpp`, `HtileClears.cpp` | depth images, layered arrays, HTILE |
| Compression data of colour images | `MetadataClears/Spans.cpp`, `MetadataClears/Writes.cpp`, `MetadataClears/Apply.cpp`, `MetadataClears/OptimalPasses.cpp`, `MetadataClears/Pipelines.cpp`, `MetadataClears/Colors.cpp` | clears through DCC and CMASK, noted early and applied when the image is used |

### 8.6 Small parts, reports, tests

| Piece | File | What it does |
|---|---|---|
| Locks, thread data, waiting | `FastLock.cpp`, `LockTurns.hpp`, `Waits.cpp`, `TickClock.cpp`, `GpuClock.cpp`, `CpuCacheProfile.cpp` | short locks, a processor core for the recorder, sleeping, clocks of processor and card, processor features found at run time |
| Reports | `Reports.cpp`, `Downgrades.cpp`, `StageCosts.cpp`, `FrameTimeline.cpp`, `BuildNotes.cpp`, `HeapSampler.cpp`, `FaultSites.cpp` | the `[recode-...]` lines, quiet fallbacks, frame stages |
| Overlay | `PerformanceOverlay.cpp` and the files beginning with `Overlay` | figures on the screen |
| Shaders of ours | `Unified/shaders` | clears, tiling, arguments, scatter |
| Offline replay of captured submissions (a test tool) | `Replay.cpp` | |
| Tests | `Unified/tests` | `execution/` needs a graphics card, `cmake/` registers them |
| Samplers | `Execution/src/WorkerSampler.cpp` | `APS5_SAMPLE_LOOP`, `_LANE`, `_BUILDER`, `_COMMITTER`, `_HOST_COPY`, `_THREADS`, `_NAMED` |

### 8.7 Outside our folder

| Piece | File | What it does |
|---|---|---|
| Vulkan recorder and device (both cores) | `Graphics/src/Recorder.cpp`, `Execution/src/VulkanDevice.cpp` | command buffers, batches, passes; ours behind `ANYPS5_UNIFIED` |
| Guest memory, second view | `Execution/src/GuestMemory.cpp`, `Execution/include/GuestMemory.hpp` | reads and writes of guest memory by the driver |
| Host writes, fault entry, protection, mapping lock | `libs/prx/libc/src/GuestArena.cpp`, `libs/prx/libc/include/WindowsMappings.hpp` | |
| Evaluation of descriptors for a capture | `shader/recompiler/Optimization/src/SrtWalker` | `SrtDescriptorEvaluation`, `SrtWalker`, `SrtTape` |
| Shader compiler | `shader/recompiler` | shared by both cores |
| Relinker and red zone | `relinker` | shared by both cores |
