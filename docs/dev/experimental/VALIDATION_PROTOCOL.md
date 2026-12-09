# Validation protocol — RAGE-native capture/replay harness (Workstream I)

**Status:** active harness spec for Phase 2/3 gates in
`docs/dev/NATIVE_BACKEND_BACKEND_PLAN.md` §4/§7. This document describes
*measurement only*: it changes no runtime code. The companion tool is
`tools/native-backend/rage_compare.py` (tests:
`tools/native-backend/test_rage_compare.py`).

## 1. Binding semantics (plan §0/§7, non-negotiable)

- The historical **15–30 FPS figures are loading-screen, presentation and
  early-frame throughput — not gameplay FPS**. Reachable 3D scene baseline is
  **≈0.2 actual rendered FPS**; player-controlled gameplay is **not yet
  demonstrated**. Never present loading/presentation FPS as gameplay or as
  evidence of a rendering improvement (plan rev. 1.0; see also
  `docs/dev/PERFORMANCE_BASELINE_2026-12-09.md`).
- **Gameplay FPS** = frames of *player-controlled 3D scene* per second,
  measured from the frame profile **with input evidence, window-targeted
  screenshots, no skipped/fabricated operations**, reported
  **cold/warm/steady-state separately** — never pooled.
- A static frame is not gameplay; a black/compile-overlay screen is a blocker,
  not FPS.
- Objective ladder: **G1** 3–5 actual FPS → **G2** 10 → **G3** 30+.

> Note on `run_gameplay_input.sh`: no such file exists on this branch or in
> any ref searched (2026-12-09). The input semantics it presumably carried
> are taken from the plan (§0/§7: “focused XTEST input”, input evidence) and
> `docs/dev/GAME_TESTING.md` (`tools/pad_input.py` writes presses to
> `APS5_PAD_INPUT_FILE`; physical controllers are opened at start/plug-in;
> keys sent to an unfocused window do not arrive). If that script lands under
> another workstream, align its logs with §6.3 below before use as evidence.

## 2. Existing infrastructure reused (verified in-tree, 2026-12-09)

| Piece | Path | Role in this protocol |
|---|---|---|
| Frame capture writer/reader | `core/libs/prx/libSceAgcDriver/Execution/include/FrameCapture.hpp` (+`FrameCaptureTrigger.hpp`, `FrameCaptureHook.hpp`) | Capture file format: `calls.bin` (`aps5-frame-calls 4`), `memory.bin`, `capture.json`. Call kinds 1–25 incl. PipelineKey/DescriptorState/SparseBind/SyncState/ShaderCapture/Present. `CompareFramePixels` = per-pixel max over **all 4 channels**; hashes are FNV-1a (`FrameContentHash`). |
| Frame recorder | `…/Execution/include/FrameRecorder.hpp`, `…/src/FrameRecorder.cpp` | Env-driven capture; renderer hook (`FrameCaptureHook::Emit`) feeds exactly the state the Vulkan command was built from. |
| Replay compare runner | `tools/frame_replay_compare.py` | Pinned two-arm replay: `baseline` vs `candidate` runtimes, manifest-sealed inputs, per-arm private shader-cache seeds, alternating trial order, warmup→seed advance. Arms: fresh process, `--strict --no-synthesize --repeat 1`, `KYTY_ASYNC_PIPELINES=0`. |
| Replay assessment/report | `tools/frame_replay_report.py` | Parses native replay JSON + host report. **Stricter than the PoC gate:** flags *any* `pixels_identical < 1` or `max_channel_diff ≠ 0`, skipped bytes, stale/failed registrations, unfinished work, truncation. Also states the limits reused in §8. |
| Capture minimizer | `tools/frame_capture_minimize.py` | DDmin-style call/chunk removal with a replay predicate; use to shrink a failing capture before filing (predicate = exit code + regex). |
| Frame profile | `tools/frame-profile.py` (+`frame-live.py` viewer) | `KYTY_FRAME_PROFILE` `frames.jsonl` (schema v2/v3): per-frame wall/stages/threads/waits/compiles/defects/skipped/fallbacks/null-images. Marks rendering *failed* on skipped/null/defect frames; separates first-presented (startup) frame from after-startup rate. This is the FPS source of truth. |
| Input | `tools/pad_input.py`, `tools/pad_timeline.py` | Scripted pad presses/timelines via `APS5_PAD_INPUT_FILE` — the input-evidence artifact for §6. |
| Title runs / clean windows | `tools/title_run.py`, `tools/performance_capture.py`, `docs/dev/GAME_TESTING.md` | Bounded native capture windows (`--trace-frames/--trace-seconds`, `--scene` operator label); a restart does **not** prove the intended scene was reached — keep scene/settings/inputs matched yourself and inspect screenshots. |

There is no separate “graphics-capture” evidence directory in-tree; frame
capture (above) is that system. Captures/logs/caches are private and stay
outside Git (plan §2).

### 2.1 Capture knobs (`FrameRecorder::Active`, verified)

| Env | Default | Meaning |
|---|---|---|
| `APS5_FRAME_CAPTURE` | — (unset = off) | Output directory |
| `APS5_FRAME_CAPTURE_AT_FLIP` | `1` | Start after N flip boundaries; `0` = first submit |
| `APS5_FRAME_CAPTURE_FRAMES` | `10` | Frames to record (≥1) |
| `APS5_FRAME_CAPTURE_AFTER_MS` | `0` | Host-time gate; when set, earlier flip/submit/present do **not** start capture |
| `APS5_FRAME_CAPTURE_AT_PRESENT` | `0` | Start at an out-of-band VideoOut present (no flip needed) |
| `APS5_FRAME_CAPTURE_TRIGGER` | — | Trigger file; takes precedence once it appears (positive count in file overrides `FRAMES`) |
| `APS5_FRAME_CAPTURE_DURATION_MS` | `0` | Stop after this duration |
| `APS5_FRAME_CAPTURE_REGISTERS` | `targeted` | `off`/`targeted`/`all` register-write recording |
| `APS5_FRAME_CAPTURE_MEMORY` | `delta` | `delta` or `snapshot` (snapshot = host backing only; unwritten GPU bytes stay visibly unreadable) |
| `APS5_FRAME_CAPTURE_ONLY_RANGES` | `0` | Store only watched ranges (long captures) |
| `APS5_FRAME_CAPTURE_RANGES` | — | `addr+size;…` watched ranges (Phase-8 producer/consumer attribution) |
| `APS5_FRAME_CAPTURE_SNAPSHOT_MS` / `_SAMPLE_MS` | `0` | Periodic snapshots / out-of-band sampler |

`capture.json` records frames, `unreadable_bytes`,
`host_only_sample_bytes`, `warnings`, optional device identity (absent →
`"unknown"` on old captures; never guess it) and `expected.references`
(FNV-1a hashes of reference display buffers, cross-checked by replay).

## 3. The gate tool: `tools/native-backend/rage_compare.py`

Offline, read-only: it launches nothing. Inputs are paired images (PPM
P6/P3, PNG via Pillow, or raw RGB/RGBA with `--width/--height`) or a replay
result JSON. numpy is used when present (PNG needs Pillow); the pure-Python
fallback refuses frames > 262144 px without numpy rather than silently
approximating.

**Metrics** (per run): windowed SSIM over RGB (11×11 Gaussian, σ=1.5,
K1=0.01, K2=0.03 — the standard Wang et al. formulation), **max channel
diff over all 4 channels** (matching `CompareFramePixels`), identical-pixel
fraction, mean |diff| (RGB). `--diff-out` writes an ×8 amplified-diff PPM.

**Default PoC gate:** `SSIM ≥ 0.99` **and** `max_channel_diff ≤ 2`.
Loosening via `--min-ssim/--max-diff` is printed in the report, never silent.

**Evidence rules enforced** (verdicts `PASS`/`FAIL`/`INCONCLUSIVE`/`INVALID`):

1. `state` ∈ {`cold`,`warm`,`steady`} is mandatory; states are summarized
   per-state (worst SSIM / worst max-diff per state), never pooled.
2. A *gameplay claim* (`--claim gameplay` or `--fps-kind gameplay`) on a
   `loading`/`presentation`/`menu`/`early_frame` scene → **`INVALID`**
   (“loading/presentation FPS is not gameplay FPS”), exit 2.
3. A gameplay claim additionally requires `scene_kind=gameplay`, input
   evidence, and window-targeted screenshots; missing any → `INVALID`.
4. Nonzero recorded `late_compiles` → `FAIL` (covered passes: zero in seeded
   runs, plan §3.5/§4 Phase 5).
5. Replay-JSON-only runs have no SSIM → `INCONCLUSIVE` (exit 1): max-diff
   there is necessary but not sufficient for the Phase 2 gate. Note the
   replay runner itself is stricter (exact identity); both facts belong in
   the report — do not conflate them.
6. Dimension mismatch → error (exit 2).

Exit codes: `0` PASS · `1` FAIL/INCONCLUSIVE · `2` INVALID/usage.

Single pair:

```sh
python3 tools/native-backend/rage_compare.py \
  --reference ref.ppm --candidate cand.ppm \
  --state warm --scene-kind composite --claim correctness \
  --late-compiles 0 --report-out report.md --json-out runs.json
```

Multi-run manifest (paths relative to the manifest; this is the form the
Phase 2/3 procedures below produce):

```json
{"label": "phase2 composite 2026-12-09",
 "runs": [
  {"reference": "cold/ref.png", "candidate": "cold/cand.png", "format": "png",
   "state": "cold", "scene_kind": "composite", "claim": "correctness",
   "late_compiles": 0, "duration_s": 120},
  {"reference": "steady/ref.png", "candidate": "steady/cand.png", "format": "png",
   "state": "steady", "scene_kind": "composite", "claim": "correctness",
   "fps": 4.2, "fps_kind": "gameplay", "input_evidence": "steady/input.log",
   "window_targeted": true, "late_compiles": 0, "duration_s": 120}]}
```

```sh
python3 tools/native-backend/rage_compare.py --manifest runs.json
python3 -m unittest discover -s tools/native-backend   # tool self-tests
```

Output is a one-page Markdown report (verdict, gate, per-run table,
per-state summary, issues, limits) plus optional JSON payload.

## 4. State definitions (report separately, always)

| State | Cache/setup | What it proves |
|---|---|---|
| **cold** | Empty shader/pipeline/driver caches; fresh process(es) | First-run translation/compile cost (cf. the preserved 666 s cold measurement — valid cold evidence, never a steady claim) |
| **warm** | Caches preserved from a prior identical run; new run stamp | Configuration-matched reuse |
| **steady** | Warm **and** no compile stalls in the measured window (profile-verified, §5) | The only state from which acceptance FPS may be quoted |

Each arm (reference/native) gets its **own** cache seed — identical cache
bytes do not establish equal warmness across builds (`frame_replay_compare`
NOTES). Equivalent conditions per A/B: same scene/save, resolution,
settings, input script, host/GPU/driver (the runner flags context or
workload-count drift between trials as issues).

## 5. Standard capture → replay → profile sequence

1. **Capture (reference truth).** Run the frozen reference renderer with
   §2.1 knobs, e.g. targeted bounded capture:
   `APS5_FRAME_CAPTURE=<dir> APS5_FRAME_CAPTURE_AFTER_MS=<ms-to-scene>
   APS5_FRAME_CAPTURE_FRAMES=10 APS5_FRAME_CAPTURE_REGISTERS=targeted`.
   Reject captures whose `capture.json` has `frames=0`, nonzero
   `unreadable_bytes`/`host_only_sample_bytes`, or warnings
   (`frame_replay_compare._capture_metadata` treats these as incomplete
   evidence and stops before launching anything).
2. **Replay A/B.** Recipe JSON with `arms.baseline` = reference runtime,
   `arms.candidate` = native runtime (full 40-hex commits, pinned tool
   paths inside each runtime), `warmups ≥ 1`, `trials ≥ 3` recommended:
   `python3 tools/frame_replay_compare.py run recipe.json --output <bundle>`
   → sealed `report.json`/`report.md`; re-derive offline with
   `… report <bundle>` (re-assesses from raw logs; tampering is detected via
   the pinned manifest). A failed warmup aborts with evidence retained.
3. **Minimize failures** with `frame_capture_minimize.py --match-regex …`
   before debugging a replay predicate failure.
4. **Live profile.** Under `KYTY_FRAME_PROFILE=<dir>`, summarize with
   `tools/frame-profile.py <dir>`; quote FPS only from
   **presented, non-partial** frames, exclude the startup frame, and treat
   `rendering: failed` (skipped/null/defects) as *no* FPS claim. Record
   wall p50/p90/p99/max, post-start compile counts, memory.
5. **Image gate.** Extract/keep the reference and candidate frames at the
   same internal resolution, reductions **off** (§7, plan §3.7 strict
   reference mode), and run `rage_compare.py` (§3). Do not stretch loading
   art to fake a fix — quarter-content loading art is guest-intended; the
   missing stage is a frontend/platform scaler (plan §3.7, §8.4).

## 6. Phase 2 — composite PoC validation (exact procedure)

Gate (plan §4): **pixel match vs reference (SSIM ≥ 0.99, max channel diff
≤ 2); stable 120 s; performance measured, no mandatory 2× threshold; no
late compiles.**

1. Pin both arms: reference = frozen renderer at `559b861423` (or current
   mainline reference build, commit recorded); candidate = native backend
   build on `experimental/native-backend-backend`. Record full commits, GPU/
   driver, internal resolution, settings (reductions off) in the manifest.
2. Seed both arms from their own warmup replay/title run (own cache per arm);
   verify the seeded store actually loads (nonzero modules) — an unproven
   seed is unhealthy evidence, per `frame_replay_compare` Kyty checks.
3. Cold arm: empty caches, run the composite capture/replay once; record
   compile counts and time-to-first-correct-frame as *cold* results.
4. Warm + steady arms: ≥3 trials each, alternating arm order; capture the
   composite frame(s) deterministically (same capture file for replay arms,
   or same scripted scene + window-targeted screenshot for live arms).
5. Stability: 120 s continuous run per arm with no ring timeout / device
   loss / crash; a timeout or device loss is a FAIL with logs retained
   (this is the known ~240 s ring class, plan §8.1 — do not paper over it).
6. Late compiles: from the steady window of the frame profile/logs, count
   post-warmup compiles for covered passes; must be **0**. Record the count
   (`late_compiles`) even when 0; unknown is reported as unknown, not zero.
7. Compare every captured frame pair with `rage_compare.py`
   (`--scene-kind composite --claim correctness`, per-state runs). PASS
   requires **every** pair at SSIM ≥ 0.99 and max diff ≤ 2 (report worst
   per state). The replay runner’s exact-identity criterion is reported
   alongside; if replay identity fails but the PoC gate passes, say so
   explicitly — that is a temporal-effect investigation, not a silent pass.
8. Performance: report cold/warm/steady separately (actual presented-frame
   FPS from the profile, p50/p90/p99/max, GPU busy, compile counts,
   memory). **No 2× threshold applies at Phase 2** — measurement only.
9. Bundle: manifest + images + `rage_compare` report/JSON + replay bundle +
   profile summary + raw logs, outside Git; update the plan’s evidence
   notes with commits and the per-state table.

## 7. Phase 3 — gameplay-PoC validation (exact procedure)

Gate (plan §4): **one opaque geometry/material pass + one compute pass;
reference-validated output; input-driven progression; path to 3–5 actual
FPS demonstrated.** This runs immediately after Phase 2.

1. Reach player-controlled gameplay on the **reference** first (loading →
   start menu → controlled 3D scene). If gameplay is unreachable, Phase 3
   cannot be claimed — loading/presentation throughput is not a substitute
   (§1). Record how progression was reached (save/scene/input script).
2. Freeze the benchmark: same save/scene/camera start, internal resolution,
   settings (reductions off for the correctness arm; any reduction arm is
   measured separately and reversibly), cache seed procedure per §4.
3. **Input evidence:** a scripted, focused input sequence tied to the run —
   `pad_input.py` timelines (`APS5_PAD_INPUT_FILE`) and/or focused XTEST
   events — with before/after **window-targeted** screenshots showing the
   input changed the 3D scene (camera/object/state must visibly differ;
   identical frames with “input sent” are not progression). Keep the log
   file path in the manifest (`input_evidence`).
4. Run reference and native arms under identical input scripts; capture:
   frame profile (presented frames only), window-targeted screenshots at
   matched moments, and the covered-pass output for the image gate.
5. **Correctness:** `rage_compare.py` with `--scene-kind gameplay
   --claim gameplay --input-evidence <log> --window-targeted` (and
   `late_compiles` from the profile). Same gate: SSIM ≥ 0.99, max diff ≤ 2
   per pair, per state. Opaque geometry/material **and** compute outputs
   are each compared (compute via its written buffer/display result — a
   skipped compute dispatch must be logged with its exact reason, never
   fabricated, plan §3.5).
6. **Performance:** actual rendered FPS from the profile over the
   player-controlled window only (exclude loading/menu/startup frames;
   exclude partial/unpresented frames), cold/warm/steady separately, with
   p50/p90/p99/max frame times. Demonstrate a credible path to **3–5 FPS**
   (G1): if steady-state is below that, the report must name the measured
   bottleneck (stage/thread from `frame-profile.py`) — loading FPS must
   not be quoted to fill the gap.
7. **Rejection checks (automatic in `rage_compare`, manual in review):**
   loading/presentation/menu FPS labelled gameplay; gameplay claim without
   input evidence or window-targeted screenshots; black/compile-overlay
   frames counted as rendered; skipped/nulled operations in the window;
   pooled cold+warm+steady numbers. Any one → INVALID, exit 2.
8. Bundle as in §6.9, plus the input script/log and the screenshot pair
   proving progression. Update plan evidence; no FPS number enters the
   plan without its state, scene kind, and evidence pointers.

## 8. Known limits of this harness (carried into every report)

From `frame_replay_report.LIMITATIONS` and plan §7, restated so reports stay
honest: replay throughput is captured-work throughput, not title FPS;
replay times are 0.001 s-quantized; host format 1 lacks physical-device
UUID and dirty-state; final display-buffer comparison does not prove
every-frame/temporal correctness; descriptive medians are not statistical
significance. Driver/OS caches, GPU clocks and scheduling are not
controlled. SSIM here is RGB-only (alpha still gates max-diff). One good
frame proves one frame — Phase 2/3 verdicts additionally require the
stability, late-compile and profile conditions above.

## 9. Revision history

| Date | Change |
|---|---|
| 2026-12-09 | Initial protocol (Workstream I): inventory of FrameCapture/FrameRecorder, replay compare/report/minimize, frame-profile; `rage_compare.py` gate tool (SSIM ≥ 0.99 / max diff ≤ 2, cold/warm/steady separation, loading-FPS-as-gameplay rejection, one-page report); exact Phase 2 composite and Phase 3 gameplay-PoC procedures. `run_gameplay_input.sh` not present on this branch — semantics sourced from plan §0/§7 + GAME_TESTING.md (noted in §1). |
