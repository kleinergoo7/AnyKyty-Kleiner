# M4a semantic loop investigation — 2026-12-08

Status: **first semantic fix implemented (EXECZ helper-lane masking); live
15-minute gate running; data-driven BLAS-header loop remains a separate task.**

## Captured failures

| Hash | Stage | Loop / guard evidence |
|---|---|---|
| `45be2e2244e0b044` | PS wave32 | 6 guarded loops; 16,384 diagnostic hit; waterfall loop with `v_cmpx`/`s_cbranch_execz` and large back edges |
| `35062359573ec117` | PS wave32 | 3 guarded loops; 16,384 hits |
| `02defa99cc8f3d1e` | PS wave32 | 3 guarded loops; 16,384 hits |
| `4b11192686436011` | PS | 3 guarded loops; 16,384 hits |
| `0d33b277a4446adf` | PS | 3 guarded loops; 16,384 hits |
| `817d9d2f8e73938d` | CS wave64 | 1 guarded loop; 1,048,576 hit; BLAS geometry-count scan |
| `fb3ca6c727da6121` | CS wave64 indirect | 4 guarded loops; 413 s ring timeout before a mark was read |

The run logs call the four 16,384 hits “compute” because
`faultManager.cpp:38-41` hard-codes that text. Their shader hashes and the
`PS debug loop guard` lines show they are **pixel** shaders. The notice text and
reported limit are diagnostics bugs; they do not change the guard itself.

## Root causes found

1. **Pixel waterfall loops (EXECZ/EXECNZ):** the loop condition is an EXEC-mask
   waterfall, not a scalar counter. `spirvEmitterFlow.cpp:931-960` ballots the
   predicate without excluding helper lanes. A helper lane whose EXEC value stays
   true can keep `s_cbranch_execz` looping after every live lane has left.
   **Fix implemented:** `ExecZero`/`ExecNonZero` ballots now AND the predicate
   with `!gl_HelperInvocation` for quad-lane pixel programs. This is a semantic
   live-lane rule, not a cap. SCC/VCC keep their existing `QuadLiveValue` path.
2. **BLAS header loop (`817d`):** the raw ISA reads the loop bound from
   `buffer_load_dword ... offset:108` (BLAS geometry count), then indexes a
   stride-64 table. A structurally invalid header (magic/version/count) can make
   the count unbounded. The 400 s capture does not contain bytes for the high
   guest range, so the value is not available. A structural BLAS-header
   validation pass is the next semantic step; it must return an empty BVH only
   when the header is structurally invalid, never clamp valid data.
3. **`fb3ca`:** the 1M guard is above the watchdog for a heavy indirect compute
   loop. Its descriptors/ranges are not in the 400 s window. A capture covering
   the 413 s dispatch and its IR is required.
4. **Guard-coverage holes:** barrier-bearing loops are correctly refused; a
   dispatcher fallback currently leaves every loop unguarded; “body value used
   after loop” refusals remain. These are not the captured failures but must be
   closed before claiming general loop safety.
5. **Empty-walk bounds are inactive** under the default `KYTY_RT_EMULATION=1`;
   enabling them would change RT results and is not a loop fix.

## Upstream research

- Donor `e5477b82bfc7` has byte-identical `LoopGuard`/`RayQueryOracle`; no newer
  loop model.
- `AnyKyty` head `37c9239f7e0a` has no post-`10880bb0` LoopGuard change.
- `fix/v117-hang` `f56cba4517` (quad-live votes) is already local as
  `75bba53518`; it does not cover EXECZ/EXECNZ helper lanes.

## Verification plan

- `kyty_shim_quad_live_value` and the loop-guard barrier/fixed-tail tests pass.
- Add a synthetic EXECZ helper-lane regression (loop exits with a helper lane
  set; no helper → same iteration count, no cap).
- Replay M2 differential and reference outputs for pixel and compute captures.
- Live 15-minute M1 gate: running at `ef21edba`; record exact result.
- Add BLAS-header validation and a capture covering the high ranges/`fb3ca`
  before claiming those two loops closed.
