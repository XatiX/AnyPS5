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

**Tracked memory.**
- Everything else the CPU writes and the GPU reads: textures, static buffers, rare updates.
- A write fault opens its 64 KiB unit. The lane consumes the dirty set when it starts a
  submission (decision 15), and the uploads are recorded in stream order before the submission's
  first run. W1 made LEGO worse with the full consume on the lane; F1 measures the lane against
  `Submit` again once the consume covers tracked memory only.
- Operations do not consume. A plan lists the tracked regions it reads; the run prologue compares
  their generations once per run.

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
  frame). Fused multiply-add on `46bc8ad89620` saves 0.5 ms but is opt-in until the 007 loader
  crash (`RenderThread +0x17bd927`) is explained.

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

## 5. Decisions

The user can reverse any of them. Numbers 1 to 18 are from revisions 1 to 3 (full text in
`archive\notes\RECODE-rev3.md`): 5 and the 4 KiB unit of 10 were replaced by 16, 6 by 14. Numbers 19 to 23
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
    as W1 (30 Nov) behind a switch and not adopted (LEGO worse); the consume still runs in the
    submit call (3.9 ms a frame at the beach). Revision 4 keeps the decision for tracked memory
    (4.3, F1).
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

## 6. Build steps

### 6.0 Where the build stands (2026-12-09)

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

Best frames (`notes\progress.json`): 007 beach 56.2 ms (r1719), Age of Mythology 16.7 ms (menu,
r1363), LEGO 47.1 ms (r1181), Ghost of Yōtei 148.6 ms (r1145), FF Resonance crashes at scene entry.

### 6.1 Cycle 1: the replay core

Cycle 1 is built as one change (0.1, decision 21): parts F0 to F9 below, then test, fix, retime
and replan. Each part has its own switch so that the fix phase can turn parts off one at a time;
at test and retime all of them are on. "Expect" is what the retime is read against; nothing here
is timed part by part.

**F0. Census counters** (built with the parts they serve, read at test).
- Stream census per 2 MiB region: frames written of the last 8, GPU writes, shader reads through
  resolved ranges against computed addresses (`[recode-stream-census]`). Shows which regions F1
  treats as stream memory and why any was demoted, on 007 and on FF (the W3 failure).
- Replay census: structural-key, run and plan hit rates per frame, misses by cause
  (`[recode-replay]`).
- Stage counters for every new stage in `[recode-stages]` (us an operation, ms a frame).

**F1. Stream memory** (4.3, decision 20). `APS5_RECODE_STREAM_MEMORY`.
- Region classifier fed by the per-page write history `PageTable::noteWritten` keeps
  (`HistoryFrames` = 8 when frame-paced); demotion on a GPU write or an unresolved read.
- Stream regions unprotected and left out of every consume (`MemoryCore::ConsumeDirty`,
  `ConsumeDirtyIn`, `RouteMemory::ConsumeNow` and `ConsumeIn`).
- Record serves an operation's stream ranges from a copy (`copyKnownBuffer`, `serveKnownBuffers`,
  `copiedInput`, `drawInput`) without page states or digests; F5 batches the copies per run.
- Tracked memory consumed by the lane at the start of each submission, not in `Submit`
  (decision 15).
- Expect: record consume and known-buffer share from 24 % towards 3 %; submit 7 ms to under 2 ms;
  write faults 796 to under 150 a frame; pictures of 007 and FF unchanged.

**F2. Structural key and runs** (4.2). `APS5_RECODE_STRUCT_KEY`.
- `DecodeState` computes the key and splits data words into the patch; `Operation` carries both;
  runs are cut at sync points.
- Expect: key and run hit rates near the r1653-sega census (98 % of operations, 372 runs a
  frame); decode at or under 1.5 us an operation.

**F3. Read lists** (4.2). `APS5_RECODE_READ_LISTS`.
- When a capture is learned, compile each stage's reads into a read list (pointer word, offset,
  width, address or key). On a later capture of the same structure, run the read list: key words
  equal means a hit with new addresses (no template change, no program build); a key word changed
  means a full capture.
- Expect: builder time per operation 23 us towards 5; capture misses 1,050 towards 100 a frame;
  lane waits at the pending limit towards 0.

**F4. Lane replay** (4.2). `APS5_RECODE_REPLAY`.
- Plans keyed by structural key; a hit emits a replay item from the lane and skips builders and
  commit; misses and verification frames (`APS5_RECODE_REPLAY_VERIFY`) take the builders. Words
  the GPU wrote stay with the shader; operations whose key words the GPU wrote take the full path
  until F8's GPU-side T# table.
- Expect: lane 2.5 us a replayed operation, 6 ms a frame; plan hits at least 95 % of operations;
  verification mismatches 0.

**F5. Record replay** (4.4). `APS5_RECODE_RECORD_REPLAY`.
- Run prologue with the stream copy batch and the generation checks, per-operation patch and emit
  of the learned command sequence, epilogue with merged write notes; per-operation fallback;
  verification frames as in 4.2.
- Expect: record 2 us an operation plus 10 us a run, 8 ms a frame. With F3 and F4 this is where
  the frame moves: about 20 ms a frame, then set by the GPU and the game's own thread.

**F6. Our work on the game's threads** (4.8).
- Host writes (`GuestCopyOut` through `GuestArenaBeginHostWrite`, `MemoryCore::PrepareHostWrite`,
  `GuestMemory::PrepareHostWrite`) without the memory core mutex, the `WindowsMappings` lock or a
  `VirtualQuery` per call; a cache for `sceAgcCreateInterpolantMapping`.
- Expect: our HLE on the render thread 12 ms towards 3 ms a frame
  (`APS5_SAMPLE_NAMED_THREAD=RenderThread`).

**F7. GPU at 14 ms a frame** (4.6).
- The largest dispatches: `845afc0d3193` (vector loads, bounds checks hoisted, fewer selects and
  conversions), `46bc8ad89620` (fused multiply-add, opt-in until the 007 loading crash is
  explained in the fix phase), `898de76ccde7`; then the copies caused by hand-overs and
  write-backs, then detiles.
- Expect: GPU busy 19 towards 14 ms a frame.

**F8. GPU results the game reads, and GPU-written tables** (4.3, 4.5).
- The GPU-side T# table (`archive\notes\DESIGN-B-PORT.md`) for tables a dispatch writes, so
  replay covers those operations.
- Readback ahead keyed by the fence: pages the CPU read after a fence in recent frames land before
  that fence is released; a census of the faults on GPU-owned pages (pages, threads, fences).
- Expect: plan hits on dispatches from 75 % towards 95 %; GPU-owned faults towards 0 a frame.

**F9. No idle spinning** (decision 23).
- Encoder, builders and lanes block after a short spin.
- Expect: idle threads' CPU near their work; no frame loss.

**Parked until 007 is at its target** (new picture faults go into the state section of
`CLAUDE.md`, not chased): LEGO B and C, FF A and the FF device loss at scene entry
(`archive\notes\PICTURE-FAULTS.md`); Yōtei indirect argument records clobbered (old C13 item 1);
staging-shadow and host-import fallbacks for known buffers (old C13 item 2); the 6-10 route unit
tests that fail on purpose-built surfaces (old C13 item 3); GPU device faults (about 1 run in 10).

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
| F | Cycle 1 (section 6.1) at the 007 beach | Lane 2.5 us a replayed operation and 6 ms a frame; record 2 us an operation plus 10 us a run, 8 ms a frame; builders misses only; GPU 14 ms a frame; our HLE on the render thread 3 ms a frame; fence waits under 5 ms a frame; 16.7 ms a frame |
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
- Risks:
  - Plan hit rates below the census (images changing per frame keep plans partial: dispatches 75 %
    full before the GPU-side T# table).
  - Stream classification: a shader that reaches stream memory through an address the CPU did not
    resolve. F0's census and the demotion rule cover it; FF is the known case to test.
  - Replay correctness: decisions learned once and replayed. The verification frames are the
    guard.
  - The GPU: 14 ms needs about 5 ms off today's 19, and the largest single saving found so far
    (fused multiply-add) is blocked by a crash.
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
