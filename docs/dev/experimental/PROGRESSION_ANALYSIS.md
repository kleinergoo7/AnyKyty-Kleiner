# Progression analysis — title stalls at loading art → black instead of gameplay

**Status:** offline log/evidence analysis only; no GPU/game run, no code changed.
**Evidence:** `/mnt/hdd/anykyty-test/phase8-20261208/gameplay/` runs
`input-0x696e70757435` ("input35", the night-city case), `input-0x70726f6731/32/33`
("prog1/2/3"), `input-0x65316431/34/35` ("e1d1/4/5"), `input-0x636f6d7039/31`
("comp9/comp1"), plus their bench twins under
`.../pipeline-reliability/bench-0x*-input/` (`config.txt`, `FrameProfile/frames.jsonl`,
`frame-profile.txt`). Prog3's gameplay dir has no `game.log`/`frame-profile.txt`;
its bench twin `bench-0x70726f6733-input/` was used for those.
**Method:** screenshot classes by size+md5 over time (shot mtimes are the wall
clock), `window.txt` FPS counters (flip clock), `[kyty-resolve]` 10 s summaries
(untimestamped, in order), and per-frame `frames.jsonl` (partial snapshots show
thread states inside the frame that never presents). Cross-clock absolutes are
approximate (offsets of tens of seconds between clocks in some runs); orderings
within one clock are exact.

## 0. Answer in one paragraph

Black is a **later** stage than the loading-art carousel, and it is not itself
the stall. The sequence is: shader-compile screen → loading-art carousel →
a guest black/callback present loop → **one first real scene frame** →
(night-city, if that frame completes). That scene frame is where every run
dies: the execute thread spends 17–40 s+ inside it in `pipeline_lookup` /
compile waits while the guest spins in `wait_label`, so either the guest
heartbeat watchdog fires (~30 s, `CLASS_RG_DIAGNOSIS.md` §2), or (pre-fix
builds) the recording thread faults with the Class H SIGSEGV `0x11a` during
the same frame. If the frame never presents, the last presented image — solid
black — stays frozen on screen. If it does present (input35: 17.4 s frame;
e1d5: 33.6 s frame), the night-city image is that single frame, presented
once and then frozen: no run in this evidence set ever shows a second,
different scene frame after it, let alone player-controlled gameplay. The
progression gate is therefore **host-side frame completion of the first
late-scene frame**, not input, save/profile, or streaming.

## 1. Phase timeline per run

Screenshot classes (identical md5 across runs noted): compile screen ≈7 kB
unique hashes; loading art >90 kB, changing every shot; black = md5
`438e994b` (5,307 B) in every run that reaches it; night-city >800 kB.

| Run (config dur / revision / seed) | Compile → art (wall) | Art → black (wall) | Black → night (wall) | Profile frames / first frame | Terminal state |
|---|---|---|---|---|---|
| input35 (240 s / `dcce95a5` / seed-base-7) | +102 s (shot-21) | shot-45 small only, +225 s | **shot-48/51 night, +240/+255 s** | 3413 / 70.7 s | frame 3411 takes 17.4 s, presents, 2 more frames, then guest SIGSEGV code-2 (record/§3) |
| prog1 (900 s / `45b36976` / base-8) | +85 s (shot-18) | **shot-56 black, +299 s** (25 shots ≈132 s) | never | 3961, frame 3962 never presented / 64.4 s | Class H SIGSEGV `0x11a` in RADV via recording thread (CLASS_H_CRASH run 2) |
| prog2 (600 s / `e4178425` / base-8) | +97 s (shot-21) | **shot-47 black, +241 s** (26 shots) | never | 3744, frame 3745 never presented / 78.0 s | same Class H `0x11a` crash |
| prog3 (900 s / `7bda74da` / base-8) | +92 s (shot-20) | **shot-65 black, +346 s** (25 shots) | never | 4898, frame 4899 never presented / 73.1 s | guest watchdog stub `0x8fd3a40` (code 1, addr 0) — Class G |
| e1d1 (300 s / `109b39f4` / base-8) | +97 s (shot-20) | **never reached in 300 s** — still art at shot-55 | — | 3622, no never-presented / 73.1 s | killed at duration still progressing (after one recovered ~40 s mid-art stall, frames 2015/2016) |
| e1d4 (300 s / `0ddf1ef3` / base-8) | +93 s (shot-18) | small-dark from +193 s, **pure black shot-42, +228 s** (20 shots) | never | 2871, frame 2872 never presented / 68.5 s | Class H `0x11a` (CLASS_H_CRASH §9 run 3) |
| e1d5 (300 s / `4c0b1517` / base-8) | +95 s (shot-18) | **shot-37 black, +200 s** (6 shots) | **shot-43 night, +234 s** (20 shots ≈106 s, identical) | 2909 / 73.3 s | frame 2909 takes 33.6 s and presents; no frame after it; GPU VM faults + watchdog stub crash |
| comp1 (120 s / `f10c3cdd` / base-8) | never (stays "Compiling shaders") | shot-13 black, +62 s, flips still advancing at 29.9 fps to kill | never | 1856 / 52.5 s | duration kill at 120 s; black here is a *presented* state at full flip rate (different early build, excluded from gate statistics) |
| comp9 (240 s / `779eec34` / base-8) | never | never | never | 260 / 38.2 s | host assert `commandRecorder.h:225` at ~47 s (`Source build 40ddebb` in log) — excluded, never reached art |

Phase identification from the images themselves: the small shots are the
host "Compiling shaders N / M" screen; the art shots are the guest loading
carousel (tilted character panels top-left, black elsewhere — e.g. prog1
shot-55, input35 shot-42); black is a plain all-black present; night-city is
a full-screen rendered city-at-night image (input35 shot-51; e1d5 shot-43,
a *different* image — distant blurred skyline vs ground-level lights).

Two ordering facts that matter:

1. **Black can appear briefly before art** (prog2 shots 19–20 at +85 s,
   prog3 shots 18–19/23, e1d5 shot-2 pre-first-frame). It is the guest's
   generic black present used between frontend states — not an error screen.
2. **Black after art is therefore a later stage** (post-load fade into the
   scene), present in both outcomes: input35 passes through a single
   small-dark shot (+225 s) into night at +240 s; e1d5 spends 6 shots
   (~32 s) black before night at +234 s. Runs that stay black did not stall
   "earlier" — they entered the same black loop and then died inside the
   following scene frame (next section), leaving the black image frozen.

## 2. The gate: the first late-scene frame never completes (or completes once)

### 2.1 Thread state inside the fatal frame (`frames.jsonl` partials)

Every black-terminal run ends with an open frame whose partial snapshot is:

| Run | Open frame | execute thread at | guest thread at | record/resolve |
|---|---|---|---|---|
| prog1 | 3962, ≥12.0 s at profile end | `dispatch;upload;wait_copies` | `wait_label` | idle / idle |
| prog2 | 3745, ≥16.0 s | `dispatch;pipeline_lookup` | `wait_label` | idle / idle |
| prog3 | 4899, ≥40.1 s | `draw;pipeline_lookup` | `wait_label` | idle / idle |
| e1d4 | 2872, ≥12.1 s | `dispatch;pipeline_lookup` | `wait_label` | idle / idle |
| e1d5 (last, completed) | 2909, 33.7 s total | `pipeline_lookup` 24.9 s + `compile_wait` 3.3 s of it | `wait_label` 29.8 s | — |
| input35 (completed) | 3411, 17.4 s total | `pipeline_lookup` 8.5 s, `wait_gpu` 5.2 s | `wait_label` 12.9 s | — |

Profile headers agree: prog1/2/3 and e1d4 list `frames that never presented:
[N+1]`; window FPS counters freeze at exactly the last completed frame
(prog1 at 3939, prog2 at 3729, prog3 at 4881, e1d4 at 2856) and never move
again, for 100+ s of black screenshots. The completed frames just before
the fatal one are trivial 33 ms callback-only frames (`callback` ≈30 ms,
`draw` = 0) — that is the black loop flipping at 30 fps *until* the scene
frame opens. E1d1, by contrast, is still completing normal draw frames
(last frame 3622: idle 40 ms, draw 5 ms) at its 300 s kill.

Whole-run thread totals say the same thing (frame-profile.txt): the guest
thread is dominated by `wait_label` in every run (input35 145.9 s/184k waits;
prog1 220.0 s/237k; prog3 283.8 s; e1d5 134.3 s; e1d4 108.4 s), and `other`
threads by `wait_gpu`. Label machinery itself is healthy during art
(`[kyty-labels]` drains are 0.02–0.9 s per 10 s summary; `cp_wait` is
99.9 % known-true) — `wait_label` dominance is the *symptom* of the guest
waiting for a frame the execute thread cannot finish, not a label bug.
Final `[kyty-resolve]` summaries collapse to `0 frames` (prog2, prog3,
e1d4, e1d5) or 1 frame (input35) in the last interval, vs ~300 frames/10 s
in the compile phase and ~150–190/10 s during art.

### 2.2 Terminal races (which clock fires first)

- **Pre-H2 builds** (prog1 `45b36976`, prog2 `e4178425`, e1d4 `0ddf1ef3`):
  Class H fault — SIGSEGV `0x11a`, RIP in `libvulkan_radeon.so` via
  `libSceAgcDriver.prx` recording thread (deferred-stream replay, no bind
  replayed on the fresh buffer; CLASS_H_CRASH §9.2). Flips stop after it.
- **Post-H2 builds** (e1d5 `4c0b1517`, prog3 `7bda74da`): no Class H fault;
  the guest watchdog stub at `0x8fd3a40` fires instead (e1d5 and prog3 both
  crash with that exact RIP/registers — cf. CLASS_RG_DIAGNOSIS §2.2), i.e.
  the heartbeat was stale ≥~30 s. Prog3's open frame reached 40.1 s.
- Input35 (`dcce95a5`): neither — the frame completes in 17.4 s, then a
  different guest SIGSEGV code-2 at `app.elf+0x649b6c8` right after a
  `[kyty-mirror]` window-move line (CLASS_RG_DIAGNOSIS §2.5).

Note the pattern in *when* builds were run: every run in this set is at
revision ≤ `7bda74da`. The cumulative per-frame sync-compile budget
(`d6788617`, CLASS_G_BUDGET.md) was committed at 02:38 during prog3's run
(02:30:56 start) and has not been exercised by any run here.

## 3. What the night-city frame is — and is not

Static, not animated: input35's two night shots (15 s apart) are byte-identical;
e1d5's twenty night shots (~106 s) are byte-identical. Frame accounting says
the same: after the completing frame (input35 #3411, e1d5 #2909) at most two
further frames complete in input35 (985 ms, 1.3 s) and **none** in e1d5,
whose window counter jumps 2879 → 2909 once and then freezes at `FPS: 0.86`.
(Breadcrumb copies in e1d5 freeze at tick 37416/sub 40915, but the same
freeze is seen in e1d1 copies while its frames still advance, so bc tick
alone is not used as evidence here.) E1d5 additionally logs kernel GPU VM faults at
02:27:12 from `kytyGpuRecord` (read of page 0 and of `0xEFDEADB`) during that
frame — so even the one presented night image was produced by a frame with
corrupt-looking GPU work, and the guest then watchdog-crashed.

Conclusion: night-city is a **frozen last-presented frame**, not a cutscene
animation and not an idle-but-alive scene. No run presents a title/menu
prompt, a second scene frame, or any player-visible response to input after
it. "Reached gameplay" has not happened in any run in this evidence set;
input35/e1d5 are one frame further than the black runs, not a different
kind of success.

## 4. What differs between input35/e1d5 and the black runs

| Factor | input35 (night) | e1d5 (night) | prog1/2/3, e1d4 (black) | Verdict |
|---|---|---|---|---|
| Seed cache | seed-base-7 | seed-base-8 | seed-base-8 | Not decisive: e1d5 reached night on base-8; prog1 on base-8 needed 0 compiles and still black. Seed mainly shifts startup-compile count/timing (180 startup compiles in input35/e1d4/e1d5, 0–1 in prog1/2/e1d1 — a revision/cache-validity artifact, PS word counts differ slightly per build). |
| Revision | `dcce95a5` | `4c0b1517` (post-H2) | `45b36976`/`e4178425`/`0ddf1ef3` (Class H), `7bda74da` (post-H2, watchdog) | Determines *which* terminal fault, not whether the frame stalls. |
| Fatal-frame duration before resolution | 17.4 s (completes) | 33.6 s (completes, watchdog then fires) | ≥12–40 s open at profile end; watchdog/H-crash first | **Race outcome**, seconds-scale. Same stall signature in all. |
| Late (source=title) compiles | 4 | 1 compute | prog2: 1, prog3: 6(+3 async) | Marker of reaching the late frame (CLASS_RG R3), not a discriminator. |
| Env | identical dump (1280×720, FSR, `ASYNC` off per config) | identical | identical | No env difference in evidence. |
| Input | same harness family (Return/Space/W synthetic, per tasking; log only shows `Pad: connected … PS4 Controller` — input-config path is redacted to `<path>`, so per-run input identity cannot be verified from the logs) | | | No evidence input differs or matters at this gate: art cycles and the black→night transition both occur under the same regime. |

Not supported by the logs (checked, absent): save/profile waits —
`[SAVEDATA:native]` mounts for `SAVEDATAPlayer` and
`…SettingsProfileSettings` succeed (`→ 0x00000000`) at ~80–91 s in every run,
before art; FPKG/streaming stalls — no guest streaming lines exist in any
`game.log` (only the env name `ANYPS5_PKGSTREAM`); frontend state logs —
none are emitted, which is why the timeline above is reconstructed from
shots/counters/profiles instead.

## 5. Ranked hypotheses

1. **H1 (high) — Execute-thread sync pipeline lookup/compile stall in the
   first late-scene frame starves guest labels/heartbeat; watchdog (~30 s)
   or Class H recording fault terminates the frame; black is the last
   presented callback frame.** Evidence: §2.1 partials (`execute;
   …;pipeline_lookup`, guest `wait_label`, record/resolve idle), pipeline_lookup
   24.9 s inside e1d5's completing frame, never-presented frames + frozen
   counters in all black runs, watchdog stub crashes in prog3/e1d5, Class H
   crashes in prog1/2/e1d4 at the same life stage. Caveat: prog1's partial
   shows `execute;dispatch;upload;wait_copies` (not lookup) at profile end —
   its stall may be upload/readback (`record.wait_copies`, eop readbacks are
   large in prog1 totals) rather than lookup; both are "execute thread cannot
   finish the frame" but they need different fixes.
2. **H2 (medium) — The late frame also contains corrupt GPU work** (e1d5 VM
   faults page 0 / `0xEFDEADB` from `kytyGpuRecord`): even when H1 is
   relieved, the next gate may be a bad draw/dispatch in this frame
   (CLASS_RG R2 family), not smooth progression.
3. **H3 (low) — Cache seed / startup-compile timing shifts the race.**
   Plausible as a timing perturbant (first-frame at 52–78 s varies), refuted
   as the gate by e1d5 (base-8, night) vs prog1 (base-8, black).
4. **H4 (refuted as the gate) — Input sequence.** Same harness reaches both
   outcomes; no interactive prompt is ever presented to accept input into.
   Input may matter after a menu exists; it cannot explain a frame that
   never presents.
5. **H5 (refuted) — Save/profile or FPKG streaming wait.** Mounts succeed in
   all runs; no streaming errors logged (§4).

## 6. Single next experiment

**Re-run the prog3 specification unchanged on current HEAD
(`d6788617`+, cumulative per-frame sync-compile budget) — one factor changed:
the build.** Same bench harness/input stamps regime, fresh copy of
seed-base-8 into a new `PipelineCache.run`, `duration=900`, 1280×720
windowed, `async=0`, plus breadcrumbs + hang-snapshot dir and the 1 s
`bc-*.txt` copier (the e1d capture setup) so tick freeze is recorded if it
recurs. Do not change input sequence or cache contents in the same run —
those are H3/H4 and changing them would confound the H1 verdict.

Success observable (all three):

1. **Frame profile:** flips advance past the old fatal frame (~4900 in prog3
   terms) with no `frames that never presented` entry open >10 s; late-frame
   `pipeline_lookup` share collapses (budget expiry → counted skips instead
   of blocking).
2. **Screenshots:** consecutive shots 15 s apart after the black loop have
   **different hashes from each other and from both night-city hashes** —
   i.e. an animated scene, not a frozen frame. (A single changed night
   image is *not* success — that is the input35/e1d5 outcome.)
3. **Window FPS counter** (= profile flip count) keeps advancing to the end
   of the run — not breadcrumb tick, which also freezes in e1d1 copies while
   that run was still flipping.

Failure mapping: watchdog stub again → H1 stall survives the budget (check
whether the partial shows lookup vs prog1-style `upload;wait_copies`);
Class H `0x11a` again → H2-fix regression, see CLASS_H_CRASH §9.5 control;
GPU VM fault without watchdog → H2 is the next gate and the late frame's
draw/dispatch data needs the lifetime trace. A run that merely reaches a
static night-city again should be classified as *frame completed, still not
gameplay* — the following frames (H2) are then the target.
