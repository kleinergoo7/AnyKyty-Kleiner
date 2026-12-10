# Class H — host RADV crash with breadcrumbs enabled: diagnosis

Date: 2026-12-10. Workstream H (diagnosis only; no GPU run, no code change — see §6).
Branch: `experimental/engine-native-backend` @ `45b36976c9`.

Inputs:

- `/mnt/hdd/anykyty-test/phase8-20261208/gameplay/input-0x65326433/game.log`
  (crash file line 35124; run start 2026-12-10 01:30:31 per frame-profile path)
- `/mnt/hdd/anykyty-test/phase8-20261208/gameplay/input-0x70726f6731/game.log`
  (crash file line 33358; run start 01:44:35, `result.txt` 01:44:28→01:51:42)

Both runs had `KYTY_GPU_BREADCRUMBS=1` and a hang-snapshot directory.
Run 1 also produced 1768 per-second `bc-*.txt` breadcrumb files in its run dir.

## 1. Crash signature (identical in both runs)

```
[libc] fatal SIGSEGV (code 1) at address 0x11a in thread <tid>
rip  libvulkan_radeon.so+0xc51529
rsi  0xb  rdi  0x0  rbp <stack>  rsp <stack>
r13  0x0  (all other regs differ per run)
frame chain from rbp:
  #1 libvulkan_radeon.so+0xbe334f   (run1) / +0xbe5956 (run2)
  #2 libSceAgcDriver.prx+0x61755b
  #3 libSceAgcDriver.prx+0x6196c9
  #4 libc.so.6+0xedc42              (thread start)
  #5 libc.so.6+0x17319c
stack words (both runs): +0xbd48c9 (emit return), +0xbf6ead
  (radv_CmdWriteBufferMarker2AMD return), +0xc6a673 (radv_CmdWriteTimestamp2
  return), run2 also +0xbf6d14 (radv_CmdWriteMarkerToMemoryAMD return)
```

Last log lines before the crash:

- Run 1: repeated `GPU: skipped zero-count indirect command 0`
  (game.log:35119-35123), at `[kyty-mem] … seconds=230` pressure peak
  (~5.0–7.5 GB local usage, `released_pipelines` climbing 8→236).
- Run 2: `ShaderRecompiler VS phase … hash=0xf4cf4fcb88315f35` (new VS compile),
  at `seconds=296–300` pressure peak (`local_usage` ≈ 7.25 GB of 8.15 GB budget).

## 2. RADV symbolization (exact; local `/usr/lib64/libvulkan_radeon.so` matches)

All seven RADV offsets land on coherent instructions in the local build
(objdump full disassembly; fault arithmetic checks out exactly):

| offset | function | instruction |
|---|---|---|
| `0xc51529` | `radv_get_user_sgpr_loc+9` | `movsbl 0x104(%rdi,%rsi,2),%eax` — fault `0 + 11*2 + 0x104 = 0x11a` with `rdi=0, rsi=11` |
| `0xbe334f` | `radv_CmdDraw+0xef` | return after `call radv_emit_all_graphics_states` (run 1) |
| `0xbe5956` | `radv_CmdDrawIndexed+0xf6` | return after same call (run 2) |
| `0xbd48c9` | `radv_emit_all_graphics_states+0x1899` | return after `call radv_get_user_sgpr_loc` |
| `0xbf6ead` | `radv_CmdWriteBufferMarker2AMD+0x6d` | return after `radv_CmdWriteMarkerToMemoryAMD` (stale stack word) |
| `0xbf6d14` | `radv_CmdWriteMarkerToMemoryAMD+0x44` | return after `radv_emit_cache_flush` (run 2, stale) |
| `0xc6a673` | `radv_CmdWriteTimestamp2+0x123` | return after `radv_write_timestamp` (stale) |

Call site in `radv_emit_all_graphics_states` (local disassembly):

```
bd48a0: test $0x4000,%r12d        ; dirty bit for this state group
bd48a7: je   bd345a               ; not dirty -> skip
bd48ad: mov  0x18e0(%rbx),%r13    ; rbx = radv_cmd_buffer; r13 = pipeline-like ptr @ +0x18e0
bd48b8: mov  $0xb,%esi            ; user SGPR 11
bd48bd: mov  %r13,%rdi
bd48c4: call radv_get_user_sgpr_loc
bd48c9: mov  %eax,%r14d           ; <- stack word [rsp+0]
```

Sibling sites for the neighbouring fields are null-guarded
(e.g. `bd3b40: mov 0x18d8(%rbx),%rdi; test %rdi,%rdi; je skip`), this one is
not: RADV assumes that when dirty bit `0x4000` is set, the pipeline pointer at
cmd_buffer+0x18e0 is non-null. That assumption holds iff a graphics pipeline
was bound on this command buffer since it was begun/reset.

**Mechanism (proven): a draw was recorded on a `VkCommandBuffer` whose
graphics pipeline was `NULL` — either `vkCmdBindPipeline(eGraphics, VK_NULL_HANDLE)`
was executed, or no bind was executed on that buffer at all. This is a
recording-time crash in `vkCmdDraw`/`vkCmdDrawIndexed`, not a `vkQueueSubmit`
crash.** `rdi=0` is the argument to `radv_get_user_sgpr_loc`, not the
`VkQueue` argument of `vkQueueSubmit`.

## 3. PRX symbolization: deployed build not present; noble build does not match

- The deployed PRX hashes reported by the main session
  (`b2284ec1…`, then `feefc12d…`) were not found anywhere on disk
  (searched `~/arch-work/**/libSceAgcDriver.prx`, the run opt dirs and
  `/mnt/hdd/anykyty-test/…/graphics/libSceAgcDriver{,.trace,.pre-trace}.prx`).
- The current noble build
  (`noble-linux-pristine/core/libs/libs/libSceAgcDriver.prx`, sha256 `f2370df2…`,
  also the current `anykyty-runs/2026-12-06-gta6/opt/libs/libSceAgcDriver.prx`)
  does **not** match the deployed bytes: at `0x61755b` it has the middle of
  `jmp` inside the `GpuBreadcrumbs::Enabled()` static-init cold path of
  `CommandScheduler::QueueSubmit` (`0x616880–0x617e10`), and at `0x6196c9` the
  middle of a `mov` inside `GpuBreadcrumbs::Detail::FormatSnapshot`. Neither
  can be a call return address. So per-function attribution of prx #2/#3 from
  the noble build would be coincidental, not evidence. (The noble `.o` files
  are LLVM bitcode/LTO, also not directly usable.)
- What can be said without the deployed binary:
  - Frame #1 differs between runs (`CmdDraw` vs `CmdDrawIndexed`) while prx
    #2/#3 are identical — #2/#3 are common callers of both draw entries
    (draw-emission/replay path), reached from a thread root (#4 = libc
    thread start). A `QueueSubmit` caller would show RADV `vkQueueSubmit`
    frames, not `radv_CmdDraw*`; the parent hypothesis "breadcrumb snapshot
    thread calls QueueSubmit" is therefore excluded by the RADV frames alone.
  - Stale stack words `radv_CmdWriteBufferMarker2AMD` /
    `radv_CmdWriteTimestamp2` show the same thread previously recorded
    buffer-marker writes (breadcrumb `Mark`, `gpuBreadcrumbs.cpp:88-96`) and
    timestamps (frame timer) into a command buffer — i.e. it is a
    submission-recording/replaying thread that had begun a marked submission,
    consistent with `CommandScheduler::RecordingThread` replay
    (`commandScheduler.cpp:967-1024`) or the guest CP thread recording
    directly. It is not the breadcrumb periodic-writer thread (§5).
  - In the Kleiner tree, `QueueSubmit` has exactly two callers
    (`commandScheduler.cpp:865` from `Submit`, `:1018` from `SubmitRecorded`);
    neither calls `CmdDraw`. Draw recording callers are
    `RenderExecutor::EmitDrawPrimitives` (`renderDraw.cpp:2598-2642`, direct
    `draw`/`drawIndexed` at :2623/:2625), `EmitValidatedIndirectDraws`
    (:2762/:2764, converting validated indirect to direct draws), and the
    deferred-replay lambdas in `commandRecorder.h:406-427`.

## 4. How the emulator can emit a draw with a null pipeline

Every draw-emission site binds a pipeline immediately before drawing:

- Normal: `vk_buffer.bindPipeline(eGraphics, pipeline.pipeline)` at
  `renderDraw.cpp:3860`, then `EmitDrawPrimitives` (:3886) /
  validated-indirect (:3980) / tessellation loop (:3961-3964).
  `pipeline_ptr==nullptr` is excluded at :3237-3241 (draw skipped) and
  cache-compile failures are excluded at `pipelineCache.cpp:6185, 6608-6628`.
  **But a non-null `Pipeline*` whose `.pipeline` handle is `VK_NULL_HANDLE`
  is not excluded at the bind site.** The cache-hit check at
  `pipelineCache.cpp:6194` only erases entries with
  `pipeline_layout==nullptr` (poisoned-entry check); an entry with layout set
  and pipeline handle null would pass and bind null at :3860.
- Thin/bound-replay: `bindPipeline(eGraphics, bound.pipeline)` at
  `renderThin.cpp:1488`, captured at :805/:2015 after a
  `pipeline.pipeline==nullptr` guard at :792/:1887 — non-null at capture.
- Mesh-as-compute: compute bind at `renderDraw.cpp:3670-3671`, graphics bind
  at :3755, then indirect/capacity draws — same null-handle exposure via
  `pipeline.pipeline` at :3755.
- Deferred recording (`commandRecorder.h:256-261, 406-427`): binds and draws
  are recorded as lambdas capturing the `vk::Pipeline` handle **by value at
  guest-record time** and replayed later on the recording thread
  (`commandScheduler.cpp:993-1001`). No lifetime pin keeps the pipeline alive
  between record and replay.

## 5. Breadcrumb thread audit (owned files): no draw/submit path exists

- Periodic writer (`gpuBreadcrumbs.h:198-219`, detached thread started on
  first `Enabled()`): calls only `FormatSnapshot` (:148-177, copies
  `Entry` structs under mutex) and `WriteSnapshotFile` (:179-196, file IO).
  No `GraphicContext`, scheduler, or Vulkan call. Cannot be the crashing thread.
- Sampler thread (`gpuBreadcrumbs.cpp:79-84`): `History::Sample` only
  (mutex + formatting of mapped markers).
- Stall-snapshot section (`gpuBreadcrumbs.cpp:45-54`): `fprintf` only.
- Device-loss report (`gpuBreadcrumbs.cpp:190-232`,
  `commandScheduler.cpp:933`): `getCheckpointDataNV` only, and only after a
  failed submit returned `VK_ERROR_DEVICE_LOST` — not reached here (no submit
  result exists; crash is during recording).
- `QueueSubmit` breadcrumb hooks (`commandScheduler.cpp:876, 917-929`):
  submission-id allocation and a post-submit `Record()` under the same mutex
  the writer copies under. No pipeline/command-buffer state touched.
- `Mark`/`MarkSubmission`/`OperationScope` (`gpuBreadcrumbs.cpp:88-96,
  262-313`): `writeBufferMarkerAMD`/`setCheckpointNV` recorded into the
  current command; pipeline state untouched. (Their presence on the crashing
  thread's stack is explained by stale stack words, §3.)
- Ownership audit of `CommandPool::TrimCompleted` (`commandScheduler.cpp:78-105`),
  recorded via `TrimPool` entries (`:305-307, 994-996`): the open deferred
  buffer carries tick `UINT64_MAX` (`CommitDeferred`, :69-72; `Retire`
  sentinel check :75-77), which protects it from both the trailing
  `freeCommandBuffers` range and the per-buffer `reset`, and blocks the
  `resetCommandPool` path. No defect found there.
- `graphics.queue` is assigned once at window creation
  (`presentation/window/vulkanWindow.cpp:1497`) and never cleared;
  `EXIT_IF(graphics.queue == nullptr)` at `commandScheduler.cpp:875` is active
  in this build (`common/assert.h:36`, non-`KYTY_FINAL`). The null-queue
  hypothesis is excluded.

**Conclusion: breadcrumbs (and the hang-snapshot machinery they share
`Requested()` with) do not cause this crash. The correlation in the two runs
is explained by both being long gameplay runs reaching the same
memory-pressure/scene-transition regime (~300 s, local VRAM 7.2–7.5 GB of
8.15 GB, pipeline releases climbing, new shader compiles) with breadcrumbs
enabled — the trigger conditions in §4 arise without any breadcrumb code.**

## 6. Ranked root causes

1. **Null pipeline handle bound immediately before a direct draw**
   (`renderDraw.cpp:3860` normal path, `:3755` mesh-as-compute, or
   `renderThin.cpp:1488`): a `Pipeline*`/`BoundDrawEntry` whose
   `vk::Pipeline` is `VK_NULL_HANDLE` reaches `bindPipeline`, leaving
   `cmd_buffer+0x18e0 == NULL` with dirty bit `0x4000` set; the next
   `CmdDraw{,Indexed}` dereferences it. Fits the exact-null fault in both
   runs, the pressure-era timing (cache churn / async-compile failures under
   budget), and run 2's crash right after a new VS compile
   (`0xf4cf4fcb88315f35`). The `pipeline_layout==nullptr`-only poison check
   (`pipelineCache.cpp:6194`) is the specific gap to close.
2. **Deferred-replay lifetime**: pipeline handle captured at record time
   (`commandRecorder.h:261`) destroyed by cache release before replay.
   Weaker fit: a destroyed handle is a dangling non-null pointer and would
   not produce fault address `0x11a` with `r13==0` in two independent runs,
   unless RADV's bind path zeroes the field for dead handles (not observed
   in the local disassembly).
3. **Draw replayed on a fresh buffer whose bind was consumed by the previous
   buffer** (submission/chunk boundary between bind and draw): no such split
   was found in the audited paths — bind+draw are emitted atomically by one
   guest-side call and replay shares one open buffer across chunks
   (`commandScheduler.cpp:970-1003`). Retained as a possibility only for
   paths not audited (e.g. a `Flush` between CommitBindings and draw inside
   `CommitThinDraw`/`ExecuteDraw*` helpers not read here).

## 7. Fix design (no code changed in Workstream H — sites are outside owned files)

Owned-file audit found no defect, so per instructions no speculative change
was made to `gpuBreadcrumbs.cpp/.h` or `commandScheduler.*`. Recommended fix
for the owning workstreams, in order:

1. **Guard every bind site against a null handle** (skip the draw, counted,
   like the existing `pipeline_ptr==nullptr` skip at `renderDraw.cpp:3237`):
   `renderDraw.cpp:3860`, `:3755`, `renderThin.cpp:1488` — i.e. require
   `pipeline.pipeline != nullptr` alongside the existing pointer checks.
2. **Close the poisoned-entry gap** at `pipelineCache.cpp:6194`: also erase /
   recompile when `pipeline == nullptr` (handle), not only when
   `pipeline_layout == nullptr`. Add the same check to the
   `m_last_graphics_pipeline` fast path (:6189-6192) and template path
   (`renderDraw.cpp:3230-3231`, `state_template->pipeline`).
3. **Pin pipeline lifetime across deferred recording** (root-cause class fix):
   when `CommandRecorder::bindPipeline` records in stream mode
   (`commandRecorder.h:256-261`), retain the pipeline (cache refcount/pin)
   until the owning chunk's `SubmitRecorded` completes
   (`commandScheduler.cpp:1007-1024` retire point). This closes cause 2 and
   hardens cause 1 races.
4. **Diagnostic for main-session validation** (no GPU run by this workstream):
   in the draw-emission sites, `EXIT_IF(pipeline.pipeline == nullptr)` with
   the pipeline key/hash logged — converts any recurrence into a clean
   diagnostic naming the exact site instead of a RADV segfault. Re-running
   either input seed *without* breadcrumbs is the control experiment: this
   diagnosis predicts the same crash signature.

## 8. Verification

- No source files changed (report only), so no TU build was applicable.
- Symbolization evidence was produced locally from
  `/usr/lib64/libvulkan_radeon.so` (objdump/nm/readelf) and the noble PRX
  (`nm`/`objdump`/`addr2line -i -f -C`); command outputs are summarized in
  §2–§3. The deployed PRX binary matching the crash offsets was not on disk,
  which is why prx #2/#3 are attributed by call-graph elimination (§3) rather
  than by address.
