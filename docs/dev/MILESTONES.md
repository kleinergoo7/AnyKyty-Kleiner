# Modernization milestones — M1–M6

- Date: 2026-12-08
- Scope: documentation and status only. No source changes.
- Authority: this is the single index for the modernization milestones. Where a
  research note, issue file or verification page disagrees with this table, this
  page and the linked evidence are the current reading.
- Basis: [the finalized architecture proposal](research/00-synthesis-architecture-proposal.md),
  [the M1 report](research/M1-2026-12-07.md) and
  [the M2 report](research/M2-2026-12-07.md).

## Status vocabulary

| Label | Meaning |
|---|---|
| **Implemented** | The code is committed on the named branch. |
| **Unit-verified** | The committed host/unit tests pass. This is not a runtime result. |
| **Runtime-validated** | The milestone acceptance gate has passed on the reference hardware under the stated profile. |
| **Outstanding** | The work or its gate is not complete. |

A milestone can be implemented and unit-verified while its runtime acceptance is
still outstanding. Do not collapse those states into "done".

## Summary

| Milestone | Status | Branch / refs | Evidence | Dependency / blocker | Next gate |
|---|---|---|---|---|---|
| **M1** — APR, shader correctness, synchronization | **Implemented; unit-verified; runtime acceptance failed** | `m1-correctness` from `pristine` @ `c3527df7f6`; commits `bd2fbb8e58`, `c0828d3a7f`, `75bba53518`; tag `m1-checkpoint-7724b45f6a`; `origin/m1-correctness` | `title-tools/evidence/2026-12-07/m1/`; [M1 report](research/M1-2026-12-07.md); [runtime deployment](RUNTIME_DEPLOYMENT.md) | The fresh unguarded 900 s attempt producer-range validation removed the count-loop path; a fresh 900 s run completed 907 s with no device loss but spent 666 s in compute-sync pipeline stalls and reached ~0 FPS at the end. M4a/pipeline are the dependencies | A 15-minute async-off run with no ring reset/device loss, or a recorded scope decision that accepts the loop as M4a work |
| **M2** — capture/replay and differential testing | **Implemented; host/unit-verified; live frame capture incomplete** | `modernization/m3-m4`; original `m2-capture-replay` from M1 checkpoint `7724b45f6a`; v4 capture/remap fixes `b3377fea9c`, `5b08aedef1`; pushed as `origin/modernization/m3-m4` | M2 report `research/M2-2026-12-07.md`; [2026-12-08 acceptance evidence](M2_VALIDATION.md); [regression evidence](REGRESSION_EVIDENCE.md); [runtime deployment](RUNTIME_DEPLOYMENT.md) | A complete live frame is blocked by the same warm-up loops; live remap replay is outstanding | Golden-frame/back-end replay on a complete live capture: deterministic same-device replay, mutation fails, twin passes |
| **M3** — Polaris validation and hardware workarounds | **Host 11/13 passed, 2 hardware skips, 0 failed** | None | Proposal §7; [baseline run](M3_VALIDATION.md); [host run](M3_HOST_VALIDATION.md); [toolchain evidence](TOOLCHAIN_EVIDENCE.md) | M1 runtime gate and the M2 replay safety net | Per-item A/B plans for DCC, sparse/PRT, wave/EXEC, pipeline/GPL and fp16; remaining skips are hardware-gated |
| **M4** — modern shader model (M4a) and precook/pipeline binaries (M4b) | **M4b pipeline infrastructure landed; M4a diagnostics/ISA analysis landed; M1 residual is a GPU-local count-image readback gap (invalid/stale read, not legitimate cost)** | `m4a-donor-port` (`ab6e13b`, merge `9e03a0e`) | Proposal §3/§5; [donor port](M4A_DONOR_PORT.md); [loop investigation](M4A_LOOP_SEMANTICS.md) | Targeted capture/sampler now exists, but the count image is GPU-local: host backing reads zero and renderer readback is unsafe. A GPU-thread staging readback is required. Arbitrary caps remain forbidden. | GPU-thread staging readback of the count image, then M1 rerun |
| **M5** — memory policy and tiering | **Out of scope for the current phase; not started** | None | Proposal §3 (M5) and §8 | M1–M4 stability and a working replay/differential harness | Deferred: no OOM/refusal abort and a stable 30-minute run |
| **M6** — optional Rust evaluation | **Out of scope for the current phase; not started** | None | Proposal §3 (M6) and §9 | M1–M5 stable and interfaces frozen; no production Rust before that | Deferred: evaluation only, behind a batched C ABI |

## M1 — APR, shader correctness, synchronization

The modernization plan calls this Phase 0 record **M1a**; it is
documentation-only. The three adapted fixes are **implemented and
unit-verified**:

| Local commit | Change | Donor ID recorded in the commit |
|---|---|---|
| `bd2fbb8e58` | APR compact write-address completion | `58f6b76f04` |
| `c0828d3a7f` | Cached-read-view mirror use on descriptor cache hits | `1ae9f70b0e` |
| `75bba53518` | Live-lane values in quad votes and subgroup reductions | `2989b0b5e7` + `f56cba4517` |

Unit evidence is 11/11 APR tests and 17/17 shader/recompiler tests in
`title-tools/evidence/2026-12-07/m1/`. The known baseline failure
`kyty_shim_mirror_admission` is unchanged from `pristine`. Two Vulkan tests are
environment-blocked inside the Ubuntu 24.04 chroot because its Mesa exposes only
about 4 GiB of sparse virtual address space.

Runtime acceptance is **outstanding**. The 600 s pass used the diagnostic guard
and truncated four compute shaders at the 1M guard; the final clean-build rerun
failed at 413 s with a ring timeout at indirect compute `fb3ca6c727da6121` and no
guard hit. This is not a 15-minute clean pass and not an M1 stability claim. The
remaining failure is the pre-existing old-shader-model runaway loop; the M1
report and this index assign the real fix to M4a, not to an arbitrary loop cap.

## M2 — capture/replay and differential testing

M2 implementation is **pushed but acceptance is incomplete**. The committed gate
log `title-tools/evidence/2026-12-07/m2/ctest.txt` is **23/23 = 6 capture/replay tests +
17 shader/recompiler tests**. The 11 APR tests are a separate run in
`title-tools/evidence/2026-12-07/m1/apr-ctest.txt`. The combined distinct coverage is
**11 APR + 6 capture + 17 shader/recompiler = 34 tests**; the 23/23 log does not
include the APR run.

What is verified: the v4 capture format and replay tools, group-tagged remap
snapshots, the capture-diff mutation cases, the host strict round-trip
(`frames_compared 2`, `pixels_identical 1.000000`), manifest-hash enforcement,
and the shader differential twin/mutant test on the host GPU. What is
incomplete: the live the PS5 title warm-up does present frames (the 240 s session presented
3865 flips), but a complete live title frame capture/replay and a live remap
round-trip are still outstanding. Strict replay
accepts every increasing group-tagged remap and restores each boundary group;
untagged, duplicate, non-increasing and multi-boundary-untagged captures are
refused. A 400 s capture records the known failing shader states, but it is a
shader-state record, not a complete deterministic frame replay.

The acceptance gate therefore remains: a complete captured frame replays
deterministically on the same device; a backend change that alters sparse
binding, descriptor state or layouts fails the comparison; and the differential
harness catches a mutated expectation while passing a hand-written twin.

## M3–M6 — status

- **M3** stays behind the M1 runtime gate and the M2 replay safety net. The 2026-12-08 final host Mesa 26.2.8 run executed the explicit 13-test set: **11 passed, 0 failed, 2 hardware skips** (`final/m3-13-final.log`); the corrected capacity/relocation fixture passes both mirror tests. The noble-chroot baseline was 8 passed / 2 mirror failures / 3 skips. This is not acceptance. Every
  Polaris claim (DCC, PRT, wave32/wave64, pipeline/GPL, fp16) needs local A/B
  evidence; reported lichii or upstream RDNA results do not transfer by
  assumption.
- **M4** is partly started. **M4b** demand promotion, recipe serving, store
  isolation and persistent pipeline binaries landed; a warm run restored 905 pipelines and 0 manifest
  builds, but it ended with a RADV driver-thread SIGSEGV at ~200 s (manifest-only
  zero-compile claim). **M4a** guard diagnostics and the ISA/count-producer
  analysis landed: the known loops are bounded 16-bit guest counts, not a
  runaway mask. The unguarded new PRX still device-loses; the guarded run lasts
  603 s but stalls, and the producer bytes are outside the existing capture.
  The donor conflict and safe next seams are in
  [M4A_INVESTIGATION.md](M4A_INVESTIGATION.md) and
  [M4A_LOOP_SEMANTICS.md](M4A_LOOP_SEMANTICS.md).
- **M5** and **M6** are out of scope for the current phase. M5 is the unified
  memory policy and pressure controller; M6 is an optional Rust evaluation only
  after M1–M5 are stable. No production Rust is planned in M1–M2 or this phase.

## Provenance caveat

The three adapted commits above are locally traceable in this repository and
their commit messages carry the donor IDs. The donor hashes named in those
messages are provenance references, not local objects. The other upstream hashes
listed in the proposal and the M1 report are **not present in local history or
remotes**. Treat their "already present" or "local implementation is equivalent"
status as a claim requiring verification against the donor refs, not as verified
ancestry. The donor IDs in the adapted commit messages remain the current
provenance.

## Related documents

- [Regression evidence](REGRESSION_EVIDENCE.md)

- [Modernization plan](MODERNIZATION_PLAN.md)
- [Architecture proposal](research/00-synthesis-architecture-proposal.md)
- [M1 status report](research/M1-2026-12-07.md)
- [M2 status report](research/M2-2026-12-07.md)
- [Project status](../STATUS.md)
- [Known issues](../KNOWN_ISSUES.md)
- [the PS5 title known issues](../../title-tools/KNOWN_ISSUES.md)
- [the PS5 title verification](../../title-tools/VERIFICATION.md)

### Fresh-cache M1 rerun (2026-12-09, `aab62aaa24`)

The 900 s async-off run with an emptied pipeline cache and unguarded shaders
failed at 588 s with an amdgpu ring timeout (`kytyGpuRecord`), so M1 is still
**failed**. Targeted capture now exists, but the count image is GPU-local: host
backing reads zero, renderer readback through `GuestGpu::HoldSubmissions` is illegal on the
GPU/CP thread and faults from a helper thread, and external `/proc` reads are blocked by Yama. The static
producer clamp (<=11) still rules out a correct 16,384-iteration word.
