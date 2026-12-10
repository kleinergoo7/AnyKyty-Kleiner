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

## 7. Frozen-frame update — 2026-12-10 (runs `input-0x70726f6731`…`6791`)

**Scope:** read-only re-analysis of the newer `prog` runs (stale replays
`6788`/`6790` excluded; `6775` has no screenshots). Method as §0–§3 plus
full-tree md5 sweep of every `shot-*.png` (shots are ~5–6 s apart, so
sub-0.2 Hz animation aliases; two PIL pixel-diffs for the overlay cases).
This section supersedes §§5–6 where they conflict.

### 7.0 Answer in one paragraph

The freeze is **not one terminal event but a proximal guest block**: after
the loading carousel and a black present loop, the guest stops submitting
new scene work — it sits in `wait_label` (or, in the cleanest case, fully
idle with ≤5 submits in 28 s) waiting for a completion that never signals,
while the host either (flood regime) presents one mostly-black frame per
9–38 s from `compile_wait`/`pipeline_lookup` with hundreds–thousands of
skipped ops per frame, or (zero-skip regime) idles/replays. The headline
15–30 FPS is the VideoOut flip/callback loop re-presenting the *same*
buffer (black, darkened carousel art, or a black buffer + host compile
overlay); it is not scene rendering at that rate. Termination is then a
race between the guest watchdog stub (`rip 0x8fd3a40`, ~28–33 s blocked),
an `fb3c` indirect-threads GPU wedge/ring, or a guest SIGSEGV — all
*downstream* of the freeze onset, which precedes them by tens to hundreds
of seconds of hash-identical screenshots. Skipped producers are a proven
contributor in the flood regime only: identical freezes occur with
0–26 total skipped ops and zero dependency-blocked lines. No run presents
an interactive prompt; harness input therefore cannot be the freeze cause
(it may still be an unmeasured later blocker, §7.3 H-C).

### 7.1 What the screenshots actually do

Full md5 sweep: of 58 runs with shots, 52 contain a run of ≥3 consecutive
byte-identical shots; the exceptions (`6736`, `6753`, `6763`, `6766`,
`6774`, `6780`) still end in a never-presented frame or a terminal fault
with no interactive image (§7.2). Three phenotypes:

| Phenotype | Evidence | Reading |
|---|---|---|
| **Terminal identical hash ≥17 shots (~85 s+)** | black `438e994b` ×19–29 (`6731` ×25, `6732` ×26, `6733` ×25, `6743` ×24, `6752` ×29, `6759` ×19, `6761` ×22); frozen **scene** `6734` `a5198ea4` 860,432 B ×24 shots 48–71, `6735` `83b18257` 864,468 B ×24 shots 46–69 (corrupt night-city, viewed), `6737` `99aeca6b` 543,634 B ×17; frozen dark frame `673a` `1ffb3481` 67,428 B ×24, `6751` `77581b03` 66,469 B ×27 | Last-presented image held while flips/death proceed. Skipped-op totals span the full range: `6735`=7, `6743`=8, `673a`=166 vs `6737`=24,061 — skip count does not gate the freeze. |
| **Hash changes, pixels don't (overlay/cursor/spinner only)** | `6791` shots 66–71 all distinct md5, then 72=73=74 `da1b9436`; PIL diff shot66↔71: **2,193 px (0.24 %)**, diff confined to the bottom compile-overlay box/cursor — background (black + degenerate diagonal lines) is pixel-identical (viewed: “Waiting for shader `0x703e50a6…` graphics-sync” → “…`0xd5009f68…` compute-sync”). `6769` shots 45↔63 differ by **151 px total** over 19 shots (identical triples `edd26930` ×3 …), diff at bottom-centre spinner/cursor; viewed image is the carousel art darkened to near-black. `6781`/`6782`/`6779` tails alternate black `438e994b` with ~6 kB overlay shots | Host overlay text (shader hash + cause + `(0 s)/(1 s)`) and the harness mouse cursor are the only motion. The guest scene behind them never advances. |
| **Images change until abrupt death** | `6736`: no ≥3 identical run; shots 39–47 all distinct, PIL shot39↔40 = 89 % pixels differ but max channel Δ ≤52 (global exposure/fade ramp: whiteout → corrupt night scene, both viewed), shot40↔47 = 100 % differ. `673b` steps in pairs/triples (580–610 kB) to its end | A corrupt fade/scene evolution at ≤1 distinct image per 5 s shot, killed mid-ramp (below). Still no stable/interactive frame at any sampled instant. |

Phase order is unchanged from §1 and is now timestamp-anchored
(shot mtime − `result.txt` start; frame profile `frame 1` line can be
off by the seconds-scale clock skew noted in §0):

- `6791`: host compile screen shots 2–25 (+11…+138 s) → carousel
  (+143…+305 s, finite art set — identical sizes recur across runs,
  e.g. 294,170 B / 270,831 B) → black/small-dark (+310…+362 s) →
  overlay+lines (+369…+413 s) → fb3c wedge/death (+415 s, `rc=0` harness end).
- `6769`: compile (+3…+81 s) → carousel (+86…+181 s) → darkened art
  (+186…+295 s, ≤151 px of change) → watchdog death.
- `6748`: compile/black interleave → carousel flashes (+199…+317 s) →
  black with a tiny top-right glyph (+323…+465 s; shot33↔24 diff in the
  sibling run `6785` is 143 px at that glyph) → watchdog death.
- `6736`: compile (+7…+62 s) → carousel (+69…+140 s) → dark frames
  (+145…+195 s) → changing corrupt scene (+202…+247 s) → ring death.

**Frame 1 is neither loading art nor 3D.** The profile line
“frame 1 first presented at …” (43–155 s across sampled runs) lands on
the *last host compile/preparing frame*: in `6791` it is +116.8 s =
shot-21 (6 kB compile screen); carousel art starts ~26 s later. In
`6769` frame 1 (= +68.6 s) falls between compile shots 22/23. FP
“graphics compiles after the first draw” therefore means “after the
first *presented compile-screen* frame” — late-scene compiles still mark
the post-black frame, but frame-1 time itself must not be read as
scene start. Presentation FPS from `window.txt` begins at frame 1 and
counts flips of whatever buffer is current (carousel → black → overlay).

### 7.2 Correlation with log events

| Run | Skipped ops (FP header) | `dependency-blocked` lines (`game.log`) | Terminal event | Open/terminal frame signature |
|---|---|---|---|---|
| `6731` | 0 (“no skipped operations”) | — (pre-B builds) | never-presented 3962 | black `438e994b` ×25 to end |
| `6735` | 7 | — | frozen scene ×24 | corrupt night-city held (viewed) |
| `6741` | 26 | 0 | ring (1 line) | frame 3502 open 18.0 s: guest `wait_label` 17.6 s, execute `wait_gpu` in readback 14.4 s |
| `6743` | 8 | 0 | never-presented 3002 | black ×24 |
| `6748` | 8 | 0 | **watchdog stub** `rip 0x8fd3a40`, code 1, addr 0, #1 `0x887c640`, `libkernel+0xcd84a` | frame 2916 open **33.2 s**: guest `wait_label` **32.7 s / 54,415 waits**, `record;replay` 26.0 s; window counter frozen at 2888 (≈25 repeated samples) |
| `6752` | 86 | 0 | **watchdog stub** (same RIP/chain) | black ×29 to end; window frozen |
| `6769` | **0** | **0** (also 0 sync-stall lines) | **watchdog stub** (same RIP/chain) | frame 1371 open **28.1 s, 100 % idle, guest `idle` 28.1 s, only 5 submits**; window frozen at 1365 (~25 samples); `[kyty-labels]` collapses 34→20→8 labels/10–13 s while execute drains the GPU 51–69×/interval “to keep a label in order” |
| `6736` | 6,865 | (pre-B) | ring 03:18:55, tick 53828 (STATUS §Class R reproduced: draw-indirect VS `6f9e9782…` PS `02defa99…`) | frame 2390 never presented; scene images still changing at death |
| `6779` | 44,284 | 3,688 | fb3c wedge candidate ×1 | tail steps of 64–164 kB frozen ×3 |
| `6781` | 6,925 | 842 | never-presented 4710 | frames 4706–4709 present at 14.0–18.7 s each, 56–87 % `compile_wait`, guest `wait_label` 11.6–17.2 s/frame, 892–1,754 skipped/frame |
| `6791` | 8,494 | 1,486 | **fb3c wedge**: `[kyty-op-ts] wedge candidate: dispatch-indirect-threads shader=0xfb3ca6c727da6121 tick=57131 … end pending`, then context lost / device-lost report | frames 4242–4246 present at 9.1–15.3 s each (60–88 % `compile_wait` in `pipeline_lookup`, guest `wait_label` 11–17 s, 900–3,265 skipped/frame); window counter 4242→4246 at **0.07–0.11 FPS**, then frozen; shots 72–74 byte-identical |
| `6783` | — (0 frames) | 0 | startup SIGSEGV, frame 1 never presented in 90.3 s (all threads idle, 606 fallback submits) | black ×18, final shot 0 bytes — startup-death outlier, excluded from freeze statistics |

`fb3ca6c7` shader-compile lines appear in every sampled log (startup
recompile), but a *wedge candidate* naming it appears exactly once in
each flood run checked (`6762/6765/6779/6781/6791`) and never in the
watchdog runs — it is a terminal GPU wedge, not the freeze onset (in
`6791` at least five 9–15 s overlay frames present *before* tick 57131).
Guest totals confirm the block is run-wide in the late phase, not a
sampling artifact: `wait_label` = 248.7 s (`6791`), 270.5 s (`6781`),
183.9 s (`6765`) of guest-thread wall time. During the carousel the
same machinery is healthy (`[kyty-labels]` ~10³ labels/10 s in `6791`).

### 7.3 Ranked hypotheses — verdicts

1. **H-E (top) — Guest blocked on a never-signalled completion for the
   late-scene submission; host cannot make it signal.** *Supported in
   both regimes.* Flood: guest `wait_label` consumes 11–17 s of every
   9–18 s tail frame while execute is in `pipeline_lookup`/`compile_wait`
   presenting overlay frames (`6791`, `6781`). Zero-skip: `6748` guest
   spins `wait_label` 32.7 s in one frame with 8 total skips; `6769`
   guest goes idle with 5 submits in 28.1 s and label production
   collapses to 8/13 s with zero skips/dep-blocks/sync-stalls. In both,
   the last-presented image freezes tens–hundreds of seconds before the
   terminal event. *Open:* no sampled log names the awaited
   label/event or its writer — that is the instrumentation gap (§7.4).
2. **H-A — Guest waiting on a never-completed producer because its op
   was skipped (budget/no-pipeline).** *Confirmed as a contributor in
   the flood regime, refuted as the necessary cause.* For: `dependency-
   blocked` lines 390 (`6759`)…3,688 (`6779`); tail frames carry
   900–3,265 skipped ops each (`6791` frames 4242–4246). Against
   necessity: freezes with 0 dep-blocked lines and 0–26 total skips
   (`6769`, `6731`, `6735`, `6743`, `6748`, `6741`) reach the same
   static image + never-presented frame. A skipped producer is one way
   for H-E's completion to never signal; device-side signal/data loss
   with the producer executed (STATUS P3/P4/P6 residuals) is another.
3. **H-D — Present-without-redraw loop inflates presentation FPS.**
   *Confirmed (measurement mechanism, not root cause).* Window counters
   read 29.97 FPS during black/dark-art stretches whose screenshots are
   byte-identical for 85 s+ (`6785`: black ×9 then ×3 while FP shows
   28.91 FPS flips after frame 1 then death); FP stage shares are
   42–52 % idle + callback in sampled runs. Headline “16 FPS after
   frame 1” averages ~4,200 trivial callback flips with a tail of
   9–38 s frames; tail presentation rate in `6791` is 0.07–0.11 Hz.
   This is why “presentation 15–30 FPS vs actual 3D ~0.2 FPS” is not a
   contradiction.
4. **H-B — Watchdog-stub termination before the scene advances.**
   *Confirmed as terminator, refuted as freeze cause.* `6748/6752/6769`
   die at `rip 0x8fd3a40` code 1 addr 0 (same chain) after 28.1–33.2 s
   blocked open frames — but identical-image stretches and frozen
   window counters precede the stub by ~100 s+ (`6769` dark-art
   triples from +186 s, death +299 s; `6748` black from +323 s, death
   ≈+570 s implied by FP span). Flood runs instead die by ring/widget
   wedge (`6791`, `6736`) with no stub line. The stub reports the
   block; it does not start it.
5. **H-F — Corrupt late-scene GPU work wedges the GPU (fb3c family).**
   *Confirmed as a second terminator, downstream of freeze onset.*
   `6791` presents ≥5 overlay frames over ~45 s before the tick-57131
   fb3c candidate; `6736`'s scene keeps changing for ~45 s before its
   ring. Wedge ≠ onset in either regime.
6. **H-C — Harness input (Return/Space/W + mouse) not reaching the
   guest.** *Undecidable from these logs; low rank as freeze cause.*
   The only input evidence in any sampled `game.log` is one
   `Pad: connected … PS4 Controller` line at +1.7…+7.2 s; no pad-read,
   button, or axis lines follow in any run, and no frontend-state logs
   exist. The mouse cursor *is* visible in screenshots (`6791` overlay
   shots, `6769` shot-50), so input reaches the window/OS layer. But
   every frozen image is a pre-interactive state (compile screen,
   loading carousel, black loop, corrupt scene) — loading states
   ignore input on real hardware too, so non-response during the
   freeze is expected regardless of pad wiring. H-C remains an open
   *later* blocker once a prompt exists; it explains none of the
   hash-freeze evidence.

### 7.4 Cheapest discriminating experiment (for H-E vs H-A branch)

One warm run in the **zero-skip regime** — replay the `6769` specification
(seed-base-10, same build/harness input stamps, 300 s duration, breadcrumb
copier + hang-snapshot dir as in that run). `6769` is the cleanest case:
0 skipped ops, 0 dependency-blocked lines, 0 sync-stall lines, freeze
onset visible as identical-triple shots, distinctive guest-idle partial.
No other factor (seed, input, env) changes in the same run.

Already-existing signals to capture at freeze (no new code): two
consecutive identical shot md5s + unchanged `window.txt` counter =
freeze declared; then read (a) the open frame's FP partial (`guest
wait_label` spin vs `guest;idle` — replicates-or-refutes the `6748` vs
`6769` sub-branches), (b) trailing `[kyty-labels]` summaries (label
production rate), (c) last `bc-*.txt` breadcrumb files (submit/tick
cadence at freeze), (d) `[kyty-op-ts]` pairs (any writer with
`end pending`).

Only if (a)–(d) stay ambiguous, add **one** rate-limited log site
(spec only, no code here): when a guest label/event wait exceeds 2 s on
the same wait, emit once per frame — wait kind, label VA, expected vs
current value, last writer submission/op (op-ts registry), writer
disposition (`executed` / `skipped:no-pipeline` /
`skipped:dependency-blocked` + shader hash), and the same record from
the watchdog-stub handler (`0x8fd3a40` path, which already dumps
registers). Bundled at zero extra runs: one rate-limited pad-read
return-code line at the PadInput read site, with the harness Return
injection timestamped in `bench.log`, settles H-C for the post-prompt
phase.

Decision mapping: writer skipped (any disposition) → H-A branch even in
zero-skip runs (producer registry missed it; cf. STATUS B4b gaps);
writer executed/submitted (op-ts end resolved) but label stale →
device-side signal/coherence loss (H-E device-side); no writer
submitted in the open frame (`6769`-like ≤5 submits) → guest waits on a
non-GPU event (flip callback/IPC/input-adjacent) → instrument that
wait's wakeup edge next. Success observable for “unfrozen” (stricter
than §§6): two shots 5 s apart differing by >1 % of pixels *outside*
the overlay/cursor boxes, window counter advancing ≥10 flips between
them, and those frames' wall time <1 s in the FP partial.
