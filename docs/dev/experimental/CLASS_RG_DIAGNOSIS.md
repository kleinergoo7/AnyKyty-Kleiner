# Class R (GPU ring) + Class G (guest abort) — diagnosis

**Status:** analysis only; no runtime code changed, no game/GPU run by this stream.
**Branch context:** `experimental/engine-native-backend` (file refs below are to this tree).
**Evidence (summarized, no log excerpts):** ring-timeout runs r2/r3b/r5 (pre-validation build, named hung op in r5); gameplay bench runs input33–39, comp6–11, bench-draw1 (validated build unless stated); r8 (ring-diagram harness rerun); pipeline-reliability reports; bounded disassembly of the guest dump segments 0000/0006 around the abort stub and its caller.

## 0. Headline hypotheses, ranked by evidence

| # | Hypothesis | Confidence | Decisive evidence |
|---|---|---|---|
| G1 | **Class G guest abort is a guest heartbeat-watchdog trap, not an allocation or pipeline failure.** A guest watchdog thread polls a heartbeat timestamp (and a 64-slot per-thread timestamp table); after ~30 consecutive ~1 s polls with no heartbeat change it calls a registered abort hook, which writes to address 0 and faults. The upstream condition is a host-induced stall (execute thread blocked in pipeline lookup / compile wait, guest waiting on labels/readbacks) lasting >~30 s. | High | Identical fault (same stub RIP, same register pattern, countdown register = 0, table-base register = dump constant) in input33, input39/E1b, comp6. Dump disassembly (§3) shows the 30-count countdown, 1 s sleeps, table stride, and the call-through-hook-then-null-write sequence. In all three runs the open frame had already exceeded ~30 s at profile write. |
| R1 | **Pre-validation ring (r5) = data-driven count loop in PS `0x3506…`** fed by an invalid 16-bit count word, amplified by memory pressure. Closed for that build. | High (closed) | Breadcrumb device-loss report names that one indirect draw; observed word `0xffff0000` in sibling diagnostics. |
| R2 | **Post-validation ring (input38) = a long-running GPU op via a path the count-word validator does not rewrite** — most likely implausible GPU/guest indirect arguments (draw or dispatch), alternatively a sibling/unguarded loop. Memory pressure is excluded as a sufficient cause. | Medium | Input38 profile signature is dispatch-readback stall, not r5's single draw; four implausible guest indirect dispatches were refused in its final seconds (proof guest indirect buffers held garbage then); PS 3506 SPIR-V grew by exactly the validation instructions (+20 words, both variants) so the original `<=` loop form is unlikely; ring fired at 2.97 GiB board / 33% local budget. Hung op was never named (no breadcrumbs in that run) — this is inference, not identification. |
| R3 | **Mesh-as-compute late compiles are a progression marker and stall contributor, not the ring trigger.** | High | Ring runs exist with zero mesh-as-compute compiles (input33/34); watchdog/stall runs exist with many (input39: 13, input36: 6, input35: 4). Late compiles mark entry into the late scene stage and contribute pipeline-lookup stall time. |
| R4 | **Board/mirror occupancy is an amplifier only.** System-tier image-heap residency (1.6–2.0 GiB in late runs) can lengthen any long op, but rings occurred at 2.97–5.22 GiB and non-rings at ~8 GiB. | High | Occupancy A/B across r5 (7.99 GiB, ring), input38 (2.97 GiB, ring), r8 (6.99 GiB, no ring), bench-game33-e5b (~5.1 GiB, no ring). |

**Race model (ties R and G together).** Three clocks compete in a stalled late frame: the kernel's ~10 s GPU lockup (ring → device lost), the guest watchdog's ~30 s heartbeat deadline (→ Class G trap), and the harness duration kill. Whichever expires first determines the observed class:

- GPU op submitted and hung → **ring first** (input38: device-lost error killed the host at ~28 s frame-open; input33: ring first, process survived the reset long enough for the watchdog to also fire).
- No GPU op hung, but execute thread blocked >~30 s compiling/looking up pipelines → **watchdog first** (E1b, comp6).
- Stall <~28 s at duration kill → **neither** (r8, comp7, comp11: open frames 18–26 s, kernel log clean).

## 1. Timeline reconstruction

All durations below are frame-profile seconds; "late gfx" = graphics compiles after the first draw (bench metric); PS words = SPIR-V word count for PS `0x3506…` variants (130371/116475 = pre-validation, 130391/116495 = validated). Board = last `[kyty-mem]` sample before termination.

| Run | Harness / build | Frames / s | Late gfx (mesh-origin) | Board / pipelines at end | Outcome |
|---|---|---|---|---|---|
| r2 | ring-diag, pre-valid. | 2553 / 160 | 4 (4) | 7.11 GiB / 767 | **Ring** T+170 s |
| r3b | ring-diag, pre-valid. | 3252 / 193 | — (0) | 7.96 GiB / 880 | **Ring** T+196 s |
| r5 | ring-diag, pre-valid. | 3746 / 229 | 11 (11) | 7.99 GiB / 1020 | **Ring** T+233 s, hung op named (draw-indirect, PS 3506) |
| input33 | bench, pre-valid. | 2619 / 177 | — (0 in log) | 5.22 GiB / 881 | **Ring** ~171 s **and watchdog trap** (frame open 30.1 s) |
| input34 | bench, pre-valid assoc. | 2670 / 176 | — (0) | 3.92 GiB* / 36* | **Ring**, frame 2671 never presented |
| input35 | bench, validated | 3413 / 232 | 4 (4) | 5.11 GiB / 896 | No ring; different guest fault (code-2 segfault, §3.4) |
| input36 | bench, validated | 2919 / 197 | 6 (6) | 5.15 GiB / 1023 | Host abort at `descriptors.cpp:5581` (pre-diagnostic build, no field values) — independent class |
| input37 | bench, validated | 921 / 86 | 0 (0) | 0.84 GiB / 22 | Mirror-admission fatal (`0x1009d50000+0x2c0000`) — independent class, fires early |
| input38 | bench, validated | 4067 / 240 | 6 (6) | 2.97 GiB / 288 | **Ring**, device lost; frame 4068 open 28.1 s, wait_gpu/dispatch-readback signature; 4 implausible indirect dispatches refused in final seconds |
| input39 (E1b) | bench + breadcrumbs, validated | 3706 / 238 | 10 (13) | 5.28 GiB / 1145 | **Watchdog trap** at ~238 s; no ring; final frame 59% pipeline_lookup, open 38.1 s |
| comp6 | bench (compute variant), validated | 3419 / 220 | 1 (1) | 5.46 GiB / 974 | **Watchdog trap** (identical stub/registers to E1b); no ring |
| comp7 | bench, validated | 3495 / 236 | 5 (4) | 4.28 GiB / 56† | Stall-killed at duration; frame open 26.1 s pipeline_lookup |
| comp8/comp9 | bench, rage-native compute cfg | 313 / 56; 260 / 47 | 0 (0) | no mem sample | **Early host assert** (`commandRecorder.h:225`) at ~47–57 s — never reached late stage; excluded from ring statistics |
| comp10 | bench, validated | 3401 / 238 | 1 (1) | 5.42 GiB / 1055 | Clean completion at duration |
| comp11 | bench, validated | 3752 / 236 | 2 (2) | 4.37 GiB / 47† | Stall-killed; frame open 18.1 s wait_gpu |
| bench-draw1 | bench, validated | — / 120 (duration) | 0 (0) | 3.92 GiB / 27 | Clean teardown at 120 s — **never reached late stage** (27 pipelines vs ~1000 late); excluded |
| r8 | ring-diag, validated | 4713 / 270 | 0 (0) | 6.99 GiB / 117† | Stall-killed; kernel clean; tick frozen ≥7 s at kill (CPU pipeline_lookup stall, 141 submits in final frame vs input38's 1491) |

\* input34's last memory sample is stale (120 s, pipeline count not yet grown) — its ring fired at low occupancy regardless.
† Low pipeline counts with multi-GiB board indicate most pipelines were already-released/cached rather than live; not comparable to the ~1000-live-pipeline runs. Progression stage is better judged by late-gfx compiles + frame count than by live pipeline count.

### 1.1 Trigger conditions (synthesis)

1. **Scene stage (necessary):** the frame must be a first-use late-scene frame — new geometry/materials entering, evidenced by late graphics compiles (sync) inside the frame and/or mirror/image-heap churn (image-heap rebinds of tens of thousands per tick; heap_texture in system tier 1.6–2.0 GiB / ~20k entries in every late run). Runs that never reach this stage (bench-draw1/120 s, comp8/9, input37 at 86 s) cannot ring or watchdog via this path. Input timing nondeterminism (startup compile time varies 42–53 s to first frame) shifts *when* the stage is reached (ring/watchdog at 170–240 s), which is why wall-clock is a poor trigger variable and frame/late-compile counts are better.
2. **Data condition (ring-specific):** a GPU op whose work bound comes from guest/GPU-written data that is invalid at that moment — a count word outside `[0,11]` (r5, proven) or implausible indirect group/vertex counts (input38's final-seconds refusals prove such data existed then; the refused dispatches themselves were not executed, but the same stale-data window plausibly fed the hung op). A correct producer can never emit the observed invalid word, so the upstream defect is in data lifetime (stale descriptor, recycled image, skipped producer, or missing producer→consumer barrier) — still unassigned; that assignment needs the count-image lifetime trace (E3 in the stream-D plan).
3. **Stall condition (watchdog-specific):** execute thread spends >~30 s inside one frame in pipeline lookup / sync compiles / readback waits, so the guest heartbeat (updated when frames/labels complete) goes stale. In E1b the final seconds show three large mesh-as-compute pixel-shader compiles (190k–200k words, 0.43–0.53 s each) inside a frame whose profile attributes 59% to pipeline lookup and which accumulated 292 blocking compiles — the 30 s is cumulative guest wait_label/readback starvation, not one compile.
4. **Amplifiers (neither necessary nor sufficient):** board/mirror occupancy (r5/r2/r3b rang near-full; input38 rang at 37% board), system-tier residency of the count/args image (PCIe latency per iteration), and breadcrumb/compile timing perturbation from the harness itself.

### 1.2 Why E1b / r8 / comp6 / comp11 did not ring — refined

- **E1b (input39):** did reach the trigger stage (238 s, 3706 frames, 10 late gfx, 13 mesh-origin compiles, board 5.28 GiB, validated PS words) and breadcrumbs were enabled — but the race was lost to the watchdog. Its final periodic breadcrumb dump (512-entry window, ~3.5 s span) ends at tick 49190/submission 53220 with ordinary mesh readback + two compute dispatches and **no PS 3506 anywhere in the window**; the last mesh-as-compute compiles in the game log occur *after* the last recorded submission-time, i.e. the execute thread stopped submitting while compiling. No GPU op was in flight long enough to trip the kernel lockup; the heartbeat expired first. Two confounds further weaken E1b as an input38 rerun: its recorded build revision differs from input38's, and it preserved only the final periodic breadcrumb dump (no 1 s snapshots, no hang-snapshot directory), so even a device-loss report would have been gated off. **E1b therefore neither names nor excludes the input38 hung op.**
- **r8 (ring-diag harness):** harness divergence, not evidence against the ring. Under `launch_game.py` without the bench synthetic-input sequence it progressed differently: more frames (4713) but **zero** late mesh compiles and zero indirect refusals — it never entered the same first-use frame (or entered a loading stall where submits had already frozen: tick frozen ≥7 s, only 141 submits in the final frame). Its final stall is CPU-side (pipeline_lookup, open dispatch 386 ms at profile write) with a clean kernel log and a frame open only 20.5 s — short of both the 10 s GPU lockup (no op running) and the ~30 s watchdog deadline (killed at duration first). r8 excludes only "validated build rings deterministically at ~240 s under every harness."
- **comp6:** same outcome class as E1b (watchdog trap, identical registers) at 220 s — confirms the watchdog path is reproducible across bench variants when the CPU stall exceeds ~30 s (frame open 34.1 s, 59% pipeline_lookup). It is not a clean run.
- **comp11 ("compB"):** inconclusive-negative. Frame open 18.1 s in wait_gpu at the 240 s duration kill — below both deadlines. A longer cap might have produced a ring (wait_gpu signature) or a watchdog trap; as run, it only shows the stall had begun.
- **comp7/comp10:** comp7 stall-killed at 26.1 s frame-open (just short of watchdog); comp10 completed 238 s in steady state with only 1 late compile — the data condition apparently never occurred in that run's input timeline. Post-validation bench runs reaching >200 s thus split roughly: 1 ring (input38), 2 watchdog (E1b, comp6), 1 other guest fault (input35), 1 host abort (input36, at 197 s before the window), 2 stall-killed (comp7, comp11), 1 clean (comp10). The ring is the minority outcome of the same late-stage stall family — which is precisely why breadcrumb capture must be armed *before* the distinction is known.

## 2. Class G deep dive (dump-verified)

Bounded reads of dump segments 0000 (code, VA `0x400000–0x936C000`) and 0006 (data, VA `0xAFE0000–0xEBC8000`) around the fault. Two premises in the tasking are corrected by the bytes (see §2.3); the corrections do not change the classification, they strengthen it.

### 2.1 The abort stub and its caller

- Stub at VA `0x8FD3A40`: `mov dword ptr [0], 0x4D8BD421` then `ret` (followed by `int3` padding). RIP in all three crashes is exactly this stub; fault address 0, SIGSEGV code 1. The immediate is a per-stub magic (same in all three runs — same stub, not per-callsite-generated at runtime).
- Return address on the faulting thread's stack is `0x887C55A`, inside the watchdog function at `0x887C190` (entry after `int3` padding). Bytes there:

  ```text
  0x887C54C  mov rax, [rip+0x5C6B08D]   ; global abort-hook function pointer (VA 0xE4E75E0, seg 0006)
  0x887C553  test rax, rax
  0x887C556  je  0x887C55A
  0x887C558  call rax                   ; hook = 0x8FD3A40 at runtime → faults inside stub
  0x887C55A  mov dword ptr [0], 0       ; reached only if hook is null
  0x887C565  int 0x41
  ```

  So the watchdog *deliberately* crashes via a registered hook, falling back to a direct null write. In the static dump the hook pointer is 0 (runtime-initialized by the guest to the stub). The stack word `0x887C55A` is simply the return address of `call rax` — present in the crash dumps exactly as predicted by this reading.

### 2.2 The watchdog loop (function `0x887C190`)

Structure from disassembly (no symbols; semantic labels inferred from constants):

- Entry initialises a singleton (two `0x401050/0x401000` lock-pair calls around global setup, one-time flag), then enters a polling loop.
- Each iteration: read a monotonic timestamp (call `0x93665C0`), sleep 1,000,000 µs (`edi=0xF4240`, call `0x93670E0`), read timestamp again, convert delta to float seconds.
- **Main heartbeat path:** if the heartbeat global (loaded into `r14`) is unchanged between polls, decrement a counter initialised to `0x1E` (30). At zero, branch to the abort block (`0x887C4EC`: `rbx=r14`, `r15=0`, fall through to the hook call). If the heartbeat changes, reset the counter to 30 and update the stored timestamp/flag.
- **Table-scan path:** a second mode scans 64 slots (`r12 = 0xAEF0A00`, stride `0x48`, per-slot entry count at `[r12+slot*72+4]`, timestamp array at `0xAEF0A08…`): for each non-null timestamp older than a float threshold constant — gated by a helper call `0xA9D450(0x89AEE1D6, 0)` whose boolean result is tested — branch to the same abort block (`0x887C4E4`). This is a per-thread stale-heartbeat scan; the helper's exact identity (registered-thread liveness check) could not be named from bounded reads and is not needed for classification.
- Crash registers match the main-path abort block in all three runs: `r12 = 0xAEF0A00` (table base, set at loop head `0x887C2AD`), `r13 = 0` (countdown exhausted), `rbx = r14` = the stale heartbeat timestamp value (differs per run, as a timestamp should), `r15 = 0`, `rax =` stub address, `rcx = 0`.

### 2.3 Corrections to the brief's dump premises

1. **The `lea r14` at `0x887C640` is not a string load.** `0x887C640: lea r14, [rip+0x5C6CCF9]` targets VA `0xE4E9340` in segment 0006. Bounded read there shows a lock object, not text: qword 0, qword `0x7FFF…FFFF`, zero field, then pointer-valued fields (`0x088815F0`-family entries at +0x20). There is no string to report; reporting one would be fabrication.
2. **`0x2A27320` is a lock-acquire, not an assert/log call.** It loads `[rdi]`/`[rdi+8]`, tests the pair for zero, and installs ownership with `lock cmpxchg16b` on the 16-byte object, touching a refcount at `[rdi+0x18]` and the thread-local lock owner via `fs:[0]`. Its pair `0x2A272D0` (called next in the wrapper) decrements the refcount and releases with `cmpxchg16b`. The wrapper at `0x887C630` is the generic guest thread trampoline: it calls the thread function through `[rbx]` (vtable slot 0) with arg `[rdi+8]`, and *after that call returns* (return address `0x887C640` — the "#1 frame" in each crash dump) it acquires the `0xE4E9340` lock, unlinks the thread object onto a free list (head globals at VA `0xE4EDB68` family), increments a counter, and releases. The second `lea`/`call 0x2A27320` pair in the wrapper (target VA `0xE4E8E90`) is the same pattern on a second lock. **The wrapper therefore plays no role in the abort decision**; it appears in crash dumps only because it called the watchdog thread function, whose frame chains directly to it.

### 2.4 Likely guest fatal condition

Not a failed allocation and not a pipeline-creation failure returned to the guest. The guest's own watchdog decided that a monitored heartbeat had not advanced for ~30 s (or a table entry exceeded its age threshold) and crashed the process deliberately. The heartbeat is advanced by guest frame/label progress; it goes stale when the host execute thread cannot complete the frame the guest is waiting on — in E1b/comp6 because sync pipeline compilation (pipeline_lookup/compile_wait) plus readback waits starve frame completion for >30 s. **Class G is thus a downstream detector of the host stall, not an independent guest bug.** Fixing the stall (or serving a fallback instead of blocking) prevents the trap; suppressing the trap would only convert it back into an indefinite hang.

### 2.5 Sibling guest fault (input35) — not the watchdog

Input35 ends with a different fault: SIGSEGV code 2 at a guest data address, RIP inside a worker called from the same thread trampoline (via `0x88817BB`), immediately after a mirror window-move log line at 232 s. No stub, no countdown registers. Bounded evidence is insufficient to classify it further (candidate: guest worker dereferencing a range whose mirror window was being moved, or an arena pointer invalidated by a concurrent repack). It is recorded here only so it is not conflated with the watchdog class; it needs its own capture (guest fault address + mirror move correlation) if it recurs.

## 3. E1c experiment design (maximise ring reproduction *with* named-op capture)

Design principles from §1: use the **bench harness** (the ring-diagram harness diverged in r8: different input sequence, no late-stage entry); arm breadcrumbs **and** the hang snapshot **and** 1 s snapshot preservation before the run (E1b's gaps); do not add timing-perturbing diagnostics (count-word marks, loop guards) in the reproduction run; expect the watchdog to race the ring, so capture must survive either outcome.

### 3.1 Primary specification (single run; repeat rule in §3.3)

| Item | Specification |
|---|---|
| Harness | Gameplay bench runner (`bench-*-input` family), same invocation as input38/E1b, **not** `run_ring_diag.sh` |
| Cache seed | Fresh copy of `seed-base-8` into a new per-run `PipelineCache.run` (do not reuse a grown cache from a previous attempt) |
| Shader/root stamp | Next unused bench stamp in the input series (bench harness generates it; record it in `config.txt`) |
| Duration | 300 s (bench default; covers ring window 170–240 s + 30 s watchdog tail) |
| Resolution / mode | 1280×720 windowed X11, `KYTY_ASYNC_PIPELINES=0`, loop guard unset, mirror-early unset, no rage-native compute env |
| Added env (only additions vs input38) | `KYTY_GPU_BREADCRUMBS=1`; `KYTY_GPU_BREADCRUMBS_FILE=<run>/breadcrumbs.txt`; `KYTY_HANG_SNAPSHOT_DIR=<run>/hang` (the last also satisfies the `StallSnapshot::Enabled()` gate in the device-loss reporter) |
| External capture (no game-env change) | (a) copy `breadcrumbs.txt` → `bc-<epoch>.txt` every 1 s for the whole run; (b) kernel-journal watcher: on `ring gfx timeout`, wait ~4 s then stop the run so the device-loss report is flushed before context teardown; (c) retain kernel log segment for the run window |
| Build precondition | Deployed driver prx must be the validated build; verify post-hoc that PS `0x3506…` compiled variants are 130391/116495 words. Record prx hash + tree revision in `config.txt` (E1b's revision differed from input38's — do not repeat that confound silently; if the current revision differs, record it and treat E1c as a new-build run, still valid for classification) |
| Concurrency | One GPU consumer at a time; do not run concurrently with other GPU validation |

### 3.2 Decision tree per outcome

| Outcome | Interpretation | Next step |
|---|---|---|
| **Ring + device-loss report names an op** | Decisive. Hash/type assign the row: PS `0x3506…`/siblings draw → validator matcher gap or indirect vertex count (distinguish by E2 count-word marks on a follow-up); compute dispatch with an unguarded-loop hash → compute-form loop hang; ordinary indirect draw/dispatch with sane shader → indirect-args bound (fix §4.1) | E2 (count-word) or E4 (args readback) targeted at the named op only |
| **Ring, no device-loss report** | Breadcrumb gating failed (env or snapshot-dir gate) — check `gpuBreadcrumbs.cpp` gates first; the 1 s snapshots still bound the hung tick to a 512-op window | Fix capture, repeat; do not change game config |
| **Watchdog trap (Class G), no ring** | CPU stall won the race. Confirm via frame profile (pipeline_lookup dominance, frame-open >30 s) + frozen breadcrumb tick. The hung GPU op (if any) was never submitted | Repeat E1c (fresh stamp/cache). If watchdog recurs twice, run a variant with late mesh pipelines *pre-warmed into the seed cache* (same bench harness/env; only cache contents differ) to remove compile stalls from the race — recorded as E1c-warm, a deliberate one-factor change |
| **Other guest/host fatal** (mirror admission, 5581, code-2 segfault) | Independent late-scene class fired first; note which, with its log signature | Classify under §4; repeat E1c only if that class is already fixed in the deployed build |
| **Clean 300 s completion** | Data condition did not occur in this input timeline (cf. comp10) | Repeat with next stamp; 3 clean runs ≈ trigger is input-timing-rare, escalate to E3 lifetime trace rather than more blind repeats |
| **Stall-killed at duration (frame open <30 s)** | Inconclusive (comp7/comp11 pattern) | Extend cap to 330 s on the repeat (one-factor change, recorded); do not silently change duration mid-series |

### 3.3 Repeat rule

Up to **N=3** primary-spec runs (fresh cache copy + fresh stamp each, identical env), stopping early on a ring-with-report. Rationale: post-validation bench rate to 300 s is roughly 1 ring in 8 late-stage runs, but that denominator includes watchdog/stall outcomes that E1c's warm variant can preempt; three attempts give a reasonable chance of one named ring without unbounded GPU time (≤15 min total). Any run that reaches a *different* terminal class is recorded and does not count against the three.

## 4. Shared-infrastructure fixes needed regardless (ranked)

File refs are to this tree (`experimental/engine-native-backend`); line numbers verified at time of writing. Evidence-branch builds (rage-native) had older line numbers; mechanisms are the same.

1. **Bound ordinary indirect-draw arguments** — `core/kyty/graphics/host_gpu/renderer/renderDraw.cpp:2644` (`EmitIndirectDrawPrimitives` emits GPU-written args unvalidated; callers at `:3844` and `renderThin.cpp:1494`). Reuse the tessellation validation pattern already in the same function (`:3766–3842`: read args/count via `BufferCache::ReadMemory`, clamp against host limits and known bounds, skip zero/out-of-bounds commands) or, preferably for GPU-written args, a GPU-side clamp pass mirroring the indirect-dispatch clamp (`renderCompute.cpp` `IndirectThreadPass` refusal path). This is the only fix that prevents a ring regardless of which shader/loop consumes the draw, and input38's final-seconds implausible-count refusals prove the data condition occurs on the dispatch side already. Cost note: per-draw host readback can stall; the count-buffer case already pay-reads in the tessellation path, and the GPU-side clamp avoids the stall entirely — choose GPU-side if the args buffer residency allows.
2. **Stop execute-thread stalls from starving the guest heartbeat (Class G upstream)** — sync graphics compiles on the execute thread (`graphics-sync … library-missing` stalls; mesh-as-compute preparation in `pipeline/shaders.cpp` `PrepareMeshFallback`, routes in `pipeline/pipelineCache.cpp`). Options in order: serve a fallback pipeline instead of blocking when lookup exceeds a frame-time budget; widen submit-ahead/async compilation for mesh-as-compute (`submit_ahead` already tracks these translations); precompile at scene load rather than first use. Success metric: no frame with `pipeline_lookup` dominance beyond ~10 s in the bench profile; watchdog traps (input33/E1b/comp6 signature) go to zero. Do **not** "fix" by suppressing the guest watchdog — it is a downstream detector (§2.4).
3. **Close count-word validator coverage + log coverage** — `core/kyty/graphics/shader/recompiler/ir/passes/CountWordDiagnostic.cpp:95–192` matcher limits (phi-in-header only `:120–122`, `U32`-only insertion `:189`, transparent-source/max-like provenance `:152–176`, placement window `:98–104`) and the sibling loops it cannot see (mask waterfall, scalar loop) plus compute loops logged as "left unguarded" in input38. Minimum: emit `site.validated` per site at compile time under the diagnostic env so a named hung shader can be checked for coverage in one run. This ranks below (1) because the validated PS 3506 `<=` loop is unlikely to be the input38 mechanism.
4. **Mirror admission: joint packing instead of refuse-on-pinned** — `core/kyty/graphics/host_gpu/renderer/cache/guestMirror.cpp:900–943` (this tree already drops the range's own scattered windows; the refuse path remains when windows are pinned by submitted work, terminating via `bufferCache.cpp:2537`). Input37's fatal at 86 s and r6/r7's oscillation are this class. Fix shape: pack the two adjacent ranges in one allocation pass, and replace refuse-after-4-repacks with wait-for-pinning-tick-and-retry under a deadline. Testable with the existing mirror admission/eviction shim tests. Independent of R/G but blocks guarded late-scene runs.
5. **Breadcrumb capture hardening (diagnostic)** — `core/kyty/graphics/host_gpu/renderer/gpuBreadcrumbs.cpp:192,238,320`: the device-loss report requires both per-operation breadcrumbs *and* an enabled stall snapshot; input38 (neither set) and E1b (breadcrumbs only, periodic dump only) both lost the named op. Minimal change: hang-snapshot-dir alone enables a minimal per-operation history. Cheap insurance for every future hang.
6. **Descriptor stage mismatch (5581) — verify, don't re-fix blindly.** This tree already contains creation-time push-stage validation across routes (`pipeline/shaders.cpp:1678–2242`, `pipeline/pipelineCache.cpp:6591`) with the commit-time check retained at `pipeline/descriptors.cpp:5583`. Remaining work is verification: zero hits with field values across E1c runs; any hit now prints route/stage/push_stages and classifies immediately (cf. stream-D H1–H4 table).
7. **Count-image lifetime (upstream of R2)** — assign stale-descriptor vs recycled-image vs skipped-producer vs missing-barrier with the designed image trace (consumer/producer serials, barrier-emitted bit, recycle flag, readback word) before changing lifetime code. This tree already carries a recycled-image trace; run it as E2/E3 follow-ups once E1c names the op. Until then, fixes (1) and (3) bound the blast radius without needing the assignment.

## 5. Falsifiability

- If E1c names PS `0x3506…` on the validated build **and** count-word marks show that site validated with an invalid word present, the loop theory for 3506 is falsified and indirect vertex count becomes prime.
- If E1c names a compute dispatch whose shader is in input38's unguarded set, R2's compute-form branch is confirmed and fix (3) outranks fix (1) for that class.
- If a warm-cache E1c-warm run rings where cold runs watchdog-trapped, the race model (§0) is confirmed and fix (2) is the Class G remedy; if it still watchdog-traps with no compiles in the final frame, the heartbeat-stall source is elsewhere (readback/label waits) and fix (2)'s target moves to the readback path.
- If the guest fault in a future run shows countdown ≠ 0 or a different stub, G1 is falsified for that instance and it should be classified separately (cf. input35, §2.5).
