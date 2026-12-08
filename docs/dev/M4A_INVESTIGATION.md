# M4a investigation — modern shader model port

Date: 2026-12-08  
Status: **blocked on a targeted port; no semantic M4a change merged.**

## Donor

- Repository: `https://github.com/simnJS/AnyPS5.git`
- Branch: `AnyKyty`
- Fetched revision: `e5477b82bfc73c71efa52cdb0f86a7d923c02e22`
  (merge commit, 2026-12-07)
- Local ref: `refs/remotes/upstream-anykyty/AnyKyty`

## Why a wholesale apply was rejected

`git merge-base HEAD upstream-anykyty/AnyKyty` has **no common ancestor**. The
diff is bidirectional, not a simple “local is behind”. Upstream would delete or
regress local features that are ahead:

- `core/kyty/graphics/shader/meshFallback.h` (local only).
- Wave32 isolation, segmented-mirror translation, reserved-DstSel handling,
  indirect-format validation, user-clip synthesis and mesh readback in the
  SPIR-V backend.
- Local `LoopGuard`/`RayQueryOracle` files are byte-identical to upstream; no
  work is needed there.
- Upstream `host_gpu`/`guest_gpu` changes are a large mirror/cache/pipeline
  cleanup and delete local policy headers (`hostImportPolicy.h`,
  `dispatchGuard.h`, `compileScheduling.h`, `descriptorHeapPolicy.h`,
  `driverCacheLoadPolicy.h`, `vulkanResult.h`).

## First batch and revert

A first batch removed the debug loop-cap env knobs from
`ShaderRecompiler.cpp` and adopted the conditional post-pass cleanup. It was
**reverted** before commit:

- Removing diagnostic knobs does not integrate the modern model and removes
  existing diagnostic behavior.
- Default behavior would still leave graphics stages unguarded; the runaway
  graphics loop would not be fixed.
- No M2 differential or runtime gate was run.

The reverted patch is preserved outside Git for inspection only:
`/tmp/opencode/m4a-debug-guard-removal.patch`.

## Safe next seams

1. **IR metadata/perf (behavior-preserving):** import upstream
   `ir/Value.*`, `ir/opcodes/ValueOpcodes.*` (`SmallUseList`, constexpr opcode
   metadata). Gate on shader unit tests and M2 differential.
2. **IR validation/dominance:** import `ir/Program.cpp` table-driven validation
   and Phi/use dominance checks. This is the real pointer/range/cycle hardening
   seam, but it may reject IR the local path accepts; gate on the differential.
3. **Do not import `backend/spirv/**` or `host_gpu/**` wholesale.** Any backend
   change must be a hand-merge that preserves wave32, mesh fallback, mirror
   segmentation and reserved-DstSel features.
4. **M1 runtime gate** must be reattempted after a semantic loop/model change;
   no arbitrary cap or skipped dispatch is acceptable.

## Required decision

M4a needs either:

- an upstream branch/variant that retains the local features above, or
- a deliberate local port with ownership per file and M2 differential gates.

Until then, M4a is **blocked**, and M4b precook/pipeline-binary integration must
not freeze caches against the old model.

## 2026-12-08 correction after the interface audit

The donor `e5477b82bfc7` is **not** a new runaway-loop model. Its
`ir/passes/LoopGuard.*` and `RayQueryOracle.*` are byte-identical to local, its
`Program.cpp` validation is semantically equivalent (same failure strings and
dominance checks), and it has no graphics/pixel loop guard. The donor is a
performance/memory refactor of the same shader model.

The safe behavior-preserving donor subset (opcode metadata, `SmallUseList`,
ResourceTracking early-out, cleanup, WaveSplit bounds) was ported on
`m4a-donor-port` and merged; see [M4A_DONOR_PORT.md](M4A_DONOR_PORT.md). The
M1 runtime gate still needs a local semantic loop model; it cannot be closed by
importing this donor or by an arbitrary iteration cap.
