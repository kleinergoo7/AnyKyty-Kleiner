# AGC inventory gate — L5 wiring spec for the integrator

**Status:** gate script complete + synthetic tests passing; runtime
wiring (T1/T2/stub counters) is **not** in this change — exact
insertion points below. Verified against branch
`experimental/rage-native-backend` (line numbers re-checked at
`177afd6d5a`; they drift, so the function names are the anchor).
Design: `AGC_TAP_DESIGN.md` §3 (schema), §4 (gate), §5.4/§5.6
(stub bypass / drop counters). Gate: `tools/rage-native/inventory_gate.py`.

## 1. What exists today (do not re-spec)

T0 is already wired in `KytyShim/src/EntryGpu.cpp`: `struct AgcTap`
(:630, env `KYTY_AGC_TAP=<path>`, `KYTY_AGC_TAP_WORDS=1` adds the hex
dword stream), `TapSubmit` (:741, `fprintf` at :751/:763),
`SubmitDescriptor` (:771) calls it at :782 after `CheckGuestRange`
(:780-ish) and before the `FrameRecorder` branch. Current record:

```json
{"serial":N,"queue":N,"addr":N,"dw":N,"caller_pc":N,"caller_pc_source":"builder_trace|unavailable","host_ra":N[,"words":"<hex…>"]}
```

`inventory_gate.py` consumes exactly this, plus the design §3 fields
(`ops`/`counts` stamped, or walked from `words` via the sibling
`agc_pass_inventory.inventory()` — same counting rules, no
reimplementation), plus the integrator fields specified in §2–§4
below. Records with neither `words` nor `ops`/`counts` are
`tap_words_missing` and hard-fail the gate (rerun with
`KYTY_AGC_TAP_WORDS=1`); a real words-off capture
(443 records, phase8 `taptest-0x74617031/tap.jsonl`) was smoke-run:
gate parses all 443 submits and FAILs with exactly that reason.

## 2. T1 — multi-submit group id (`SubmitMany`)

**Problem:** T0 sees N unrelated submits; one
`sceAgcDriverSubmitMultiDcbs(count=8)` is indistinguishable from 8
single submits.

**Add to `Execution/include/Driver.hpp`** (next to `AgcDriver::Submit`
decl, :16):

```cpp
namespace AgcDriver {
// AGC tap (EntryGpu.cpp): 0 = tap disabled. Begin returns group id.
std::uint64_t AgcTapBeginGroup(std::uint32_t count);
void AgcTapEndGroup();
void AgcTapNoteStubBypass(const char* site);   // sec.4
bool AgcGnmTapBeginMerged(std::uint32_t count); // sec.5 (optional-lite)
}
```

**Define in `KytyShim/src/EntryGpu.cpp`** next to `AgcTap` (:630):

```cpp
struct AgcTapGroupTls {
    std::uint64_t id = 0, prev_id = 0;
    std::uint32_t index = 0, count = 0, prev_index = 0, prev_count = 0;
    bool gnm_merged = false;
};
thread_local AgcTapGroupTls g_tap_group;

std::uint64_t AgcTapBeginGroup(std::uint32_t count) {
    auto& tap = Tap(); tap.Init();
    if (tap.file == nullptr) return 0;
    auto& tls = g_tap_group;
    tls.prev_id = tls.id; tls.prev_index = tls.index; tls.prev_count = tls.count;
    tls.id = tap.next_group.fetch_add(1) + 1;   // new atomic in AgcTap
    tls.index = 0; tls.count = count;
    return tls.id;
}
void AgcTapEndGroup() { auto& t = g_tap_group;
    t.id = t.prev_id; t.index = t.prev_index; t.count = t.prev_count; }
```

(`AgcTap` gains `std::atomic<std::uint64_t> next_group{1};` and
`std::atomic<std::uint64_t> stub_hits{0};`. Note the pre-existing
unsynchronised `tried`/`Init()` race at :637 — switching to
`std::call_once` is a safe drive-by, not required.)

**Call site — the only one needed for AGC:** `Submit/src/Dcb.cpp`,
`AgcDriver::SubmitMany` (:18). Insert after validation
(`CheckRange` pair, :25) and before the loop (:27):

```cpp
const auto tap_group = AgcDriver::AgcTapBeginGroup(count); (void)tap_group;
struct TapGroupGuard { ~TapGroupGuard() { AgcDriver::AgcTapEndGroup(); } } tap_guard;
```

All multi paths funnel here: `sceAgcDriverSubmitMultiDcbs` (Dcb.cpp:169),
`sceAgcDriverAgrSubmitMultiDcbs` (:179), `sceAgcDriverSubmitMultiCommandBuffers`
(`Submit/src/CommandBuffer.cpp`:30 — its `queue_context+4` decode at :32
is unchanged), `sceAgcDriverSubmitMultiAcbs` (`Submit/src/Acb.cpp`:23).
Single submits (`SubmitDcb` Dcb.cpp:164, `SubmitCommandBuffer`
CommandBuffer.cpp:18, `SubmitAcb` Acb.cpp:13) emit `group:0`.

**Emission in `TapSubmit`** (EntryGpu.cpp:741): read the TLS before
taking `tap.mutex`, emit flat fields, then advance the index
(same thread drives the whole `SubmitMany` loop):

```cpp
const auto& tg = g_tap_group;
const std::uint64_t gid = tg.id; const std::uint32_t gidx = tg.index;
if (gid) ++g_tap_group.index;
// in the fprintf format string, after "dw":%u :
,"group":%llu,"group_index":%u,"group_count":%u
```

JSONL field meanings: `group` = group id (0 = not a multi-submit),
`group_index` = 0-based position in the `SubmitMany` call,
`group_count` = declared `count`. (The gate also accepts a nested
`"group":{"id":..,"index":..,"count":..}` object; flat is what to emit.)

**Gate use:** groups with a declared count are checked for index
completeness — a gap is `group_gap` FAIL with the group id as
evidence. Records without a group next to grouped ones are a warning
only (single submits are group 0 by design).

## 3. T2 — flip joins (EOP-split)

**Problem:** `Entry::Submit` (EntryGpu.cpp:459) splits a submission
at EOP-flip `RELEASE_MEM` tokens (`FindEopFlipPoints`,
`KytyShim/src/EntryPure.cpp`:113; `EopFlipPoint{end,token}`,
`EntryPure.hpp`:25 — `end` = dword offset just past the 8-dword
release packet) and injects a synthesized flip packet per point
(`SubmitFlipPacket`, EntryGpu.cpp:446, called :491 in the split loop
:489–493). The reference `submitScan` counter therefore counts
post-split segments; T0 sees the pre-split stream. Without the join,
the submits residual is unexplained and the gate FAILs — by design.

**Compute the join inside `TapSubmit`** (cheapest correct place: it
already has the validated span; `FindEopFlipPoints` is pure):

```cpp
// before acquiring tap.mutex, only when tap.file != nullptr && queue == 0:
std::vector<PendingEopFlip> pending;
{ std::lock_guard lock(state().eopMutex); pending = state().eopFlips; }
// PendingEopFlip{token, info} at EntryGpu.cpp:270; FlipInfo fields:
// handle/index/mode/argument (Execution/include/VideoOutput.hpp:30)
std::vector<std::uint32_t> tokens; …
auto points = FindEopFlipPoints(span, tokens);   // EntryPure.hpp:36
```

Emit, per point, into the same record:

```json
"flip_join":[{"token":67108865,"offset_dw":11,"handle":7,"index":2,"mode":1,"argument":0}]
```

Always emit `flip_join` (possibly `[]`) on queue-0 records when the
tap is on — the gate treats a *missing* key as "unjoined" and a
present empty list as "verified no splits". Note `TapSubmit` runs
before `Entry::Submit` consumes the tokens, so the snapshot matches
what the split loop will do. Lock order: snapshot `eopMutex` is taken
before `tap.mutex`; no path holds `tap.mutex` then `eopMutex` — keep
it that way.

**Gate use:** expected scan submissions =
`tap_submits + Σ(nonempty_segments − 1 + joins)` per record, where a
join at `offset_dw` ends a segment (empty segments are skipped by
`SubmitWords`, EntryGpu.cpp:440, so they contribute nothing — the
gate counts nonempty segments from the offsets and `dw`). Offsets
outside `(0, dw]` or duplicate tokens in one record are
`flip_join_invalid` FAIL.

**CPU flips and reserves** (not in the guest stream at all — design
T2): emit side records (no `serial` collision; the gate counts them
separately and does not treat them as submits):

- In `AgcDriverSubmitFlip_nid_postfix` (EntryGpu.cpp:902), after
  `RequireOutput` succeeds: `{"type":"flip","flip_kind":"cpu","handle":N,"index":N,"mode":N,"argument":N}`
- In the `reserve` lambdas of `AgcDriverReserveEopFlip_nid_postfix`
  (:923, push at :931-ish) and `...At_nid_postfix` (:941), only on the
  successful-allocation return path:
  `{"type":"flip","flip_kind":"reserve_eop","token":N,"handle":N,"index":N,"mode":N,"argument":N}`
  (not on the `EopFlipAlreadyReserved` throw or the limit-0 return)
- In `AgcDriverSuspendPoint_nid_postfix` (:834):
  `{"type":"suspend"}` (frame-window alignment marker for `--window delta`)

All three go through the same `tap.mutex`/`fprintf` discipline as
`TapSubmit`, no-op when `tap.file == nullptr`.

## 4. `tap_bypass_stub_hits` — stub-bypass counter

**Problem (design §5.4):** submit-like exports that are stubs never
reach T0 *or* the reference scan — both sides agree spuriously on an
incomplete inventory. Any hit must invalidate a "complete" verdict.

**Counter:** `std::atomic<std::uint64_t> stub_hits{0}` in `AgcTap`
(EntryGpu.cpp:630), bumped by `AgcDriver::AgcTapNoteStubBypass(site)`
(declared §2): increments the atomic, and if the tap file is open
appends one side record under `tap.mutex`:

```json
{"type":"stub","site":"sceAgcDriverSubmitMultiCommandBuffersDirect","stub_hits":N}
```

`TapSubmit` also stamps the cumulative snapshot
`"stub_hits":N` into every submit record (cheap atomic load).
Gate precedence: max of (stub side-record `stub_hits`, per-record
snapshots, `stub_hits_by_site` in a `{"type":"summary",…}` record if
you emit one at shutdown). `stub_hits > 0` FAILs unless
`--allow-stub-bypass` (discovery runs).

**Sites to instrument** (first line of the body; submit/flip/suspend
paths that silently drop guest work — not the whole stub surface):

| Site | File:line | Why |
|---|---|---|
| `sceAgcDriverSubmitMultiCommandBuffersDirect` | `Unimplemented.cpp`:249 | multi-CB submit, returns unavailable |
| `sceAgcDriverSubmitToRazorACQ` | `Unimplemented.cpp`:253 | submit-to-scope |
| `sceAgcDriverSubmitReprojectionAcb` | `Unimplemented.cpp`:275 | ACB submit (`NotImplemented` throw) |
| `sceAgcDriverSuspendPointSubmitDirect` | `Unimplemented.cpp`:257 | frame boundary |
| `sceAgcDriverSuspendPointSubmitCdbg` | `Unimplemented.cpp`:280 | frame boundary |
| `sceAgcDriverSubmitToHDRScopesACQ` | `Export.cpp`:101 | submit-to-scope |
| `sceAgcDriverIDHSSubmit` | `Export.cpp`:56 | submit-shaped, currently stub |
| `sceAgcDriverSuspendPointSubmit` | `Export.cpp`:106 | frame boundary (the `*_nid_postfix` at EntryGpu.cpp:834 is a different, working entry) |
| `sceAgcDriverSetFlip` | `Export.cpp`:76 | flip path |

Deliberately **not** in the bypass set (informational only, do not
count): `GetRegShadowInfo{,Agr}` (Export.cpp:36,:41) and
`SetupRegisterShadow` (:96) — register-shadow queries, design §1.2;
instrumenting them would flood the counter on titles that merely
probe. If the integrator wants them tracked later, gate them under a
separate `shadow_stub_hits` field.

**Drop counter (design §5.6), same change:** `TapSubmit` currently
`fprintf`s synchronously and silently loses records on error. Add
`std::atomic<std::uint64_t> dropped{0}` in `AgcTap`; increment when
the `FILE*` is null-after-init-failure with `KYTY_AGC_TAP` set, or
when a write/flush fails; stamp `"dropped":N` cumulatively per
record (or emit in the summary record). `dropped > 0` FAILs unless
`--allow-drops`.

## 5. T5-lite — GNM merge flag (only for GNM-path titles)

`libSceGnmDriver` `SubmitLocked` (Export.cpp:379)
`MergeEngines` (:304, call :386) destroys the DCB/CCB boundary before
T0, and submits a synthesized frame-start packet (:390) plus one
merged buffer per pair (:393) via `AgcDriverSubmitGraphics_nid_postfix`
— all of which T0 *does* see, so counts still reconcile; only the
granularity is wrong (design §5.5). Lite wiring: in `SubmitLocked`,
wrap the merged-submit loop (:393) with `AgcTapBeginGroup(count)` /
`AgcTapEndGroup()` and set the TLS `gnm_merged` flag (make
`AgcTapBeginGroup(count, bool merged=false)`), emitting
`"gnm_merged":1` on those records. The gate then buckets any GNM-path
residual under `gnm_merge` with those serials as evidence instead of
leaving it unexplained. Skip entirely for AGC-only titles.

## 6. Reference format (verified, with one correction)

Task brief said "game.log DebugCounters lines". Sampled reality
(55 logs under `<data-disk>/anykyty-test/phase8-20261208/**/game.log`):
**no log contains a DebugCounters line.** The reference that exists
is the cumulative submit-scan line emitted every ≥10 s by
`GuestGpu::ScanAhead` (`graphicsRun.cpp`:978–989, call sites
`Submit`:424 / `SubmitCompute`:442 — i.e. post-EOP-split, per
segment, which is why §3's equation holds):

```
[kyty-submit-scan] submissions 2909; draws 1236, dispatches 71; sent to translation: draws 8, dispatches 12; seen before 1287; queue full 0; ray tracing library programs 0; indirect draws with a draw index 0; scans ended by rewind 2908, unreadable memory 0, unknown packets 0, budget 0, errors 0; translation errors 0
```

Parser status over the 55 sampled logs: 50 parse (submit-scan
present), 5 have no sample line (runs shorter than the 10 s logging
interval or scan-ahead disabled — no reference exists to gate
against; the gate exits 2 rather than guessing). Fields used:
`submissions`, `draws`, `dispatches`, scan ends
(`rewind/unreadable/unknown packets→malformed/budget/errors`).
`sent_*`/`seen_before` are ahead-translation dedup counters
(`graphicsRun.cpp`:900–913) and do **not** affect `draws` totals —
reported in the verdict reference block, never reconciled.
`Common::DebugCounters` (`core/kyty/common/debugCounters.h`:12) has
no log emitter today; if the integrator adds one, the gate parses
lines with ≥2 of `Draws=/DrawInstances=/IndirectDraws=/Dispatches=/QueueSubmits=`
as a *secondary* comparator (`QueueSubmits` there is the host
`vkQueueSubmit` count, `commandScheduler.cpp`:915 — informational
bucket `queue_submits_host_vk_count`, never a guest comparator;
`IndirectDraws`/`DrawInstances` are execution-side expansions,
bucket `indirect_expansion`).

Barrier counts have no reference counter in either source (design
§4): the verdict reports per-queue tap barriers and marks the
comparison `barrier_reference_unavailable` unless a
`--reference-json` supplies `barriers:{…}`, in which case each kind
is reconciled like draws/dispatches.

## 7. Bucket vocabulary (gate output)

Every residual must land in one of these, each with packet-offset
evidence (`serial`/`queue`/`offset_dw`, capped by `--evidence-limit`):

| Bucket | Side | Evidence |
|---|---|---|
| `indirect_buffer_contents` | ref > tap | `IndirectBuffer` ops (tap cannot dereference; scan recurses) |
| `tap_words_missing` | ref > tap | records with neither words nor ops |
| `stub_bypass` | either | `tap_bypass_stub_hits` (+ site breakdown) |
| `tap_dropped_records` | either | drop counter |
| `gnm_merge` | ref > tap | `gnm_merged` records (T5) |
| `scan_unreadable_truncation` | tap > ref | ref unreadable ends |
| `scan_budget_truncation` | tap > ref | ref budget ends |
| `scan_malformed_truncation` | tap > ref | ref unknown-packet ends |
| `scan_error_truncation` | tap > ref | ref error ends |
| `dispatch_indirect_scan_filter` | tap > ref, quantified | tap `DispatchIndirect` ops (walker counts any; scan only canonical headers, `submitScan.cpp`:197–206) |
| `rewind_semantics` | tap > ref | rewind on both sides |
| (submits) `eop_split` via `flip_join` | scan submissions | join offsets (see §3 equation) |

Hard failures regardless of bucketing: `stub_hits>0`, `dropped>0`,
incomplete records, malformed tap lines, duplicate serials,
`dw_mismatch`, `flip_join_invalid`, group gaps (each `--allow-*`
override exists for discovery runs; defaults are strict).

## 8. Integrator runbook (exact commands)

```sh
# 0. Gate self-tests (synthetic, no GPU):
python3 tools/rage-native/test_agc_pass_inventory.py
python3 tools/rage-native/test_inventory_gate.py

# 1. Build (full build, docs/dev/BUILD.md "Full build"):
git submodule update --init --recursive
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build --target libs relinker --parallel
#    (libs target = build/core/libs/libs; convert title per docs/dev/GAME_TESTING.md)

# 2. Capture run — tap ON (words mandatory) + profile log for the scan line:
mkdir -p /tmp/opencode/agc-gate
KYTY_AGC_TAP=/tmp/opencode/agc-gate/tap.jsonl KYTY_AGC_TAP_WORDS=1 \
APS5_PROFILE_DRAW=1 APS5_LOG_TIMESTAMPS=1 \
setarch x86_64 -R timeout 600 ./app.elf > /tmp/opencode/agc-gate/game.log 2>&1
#    Run >= ~30 s so at least two [kyty-submit-scan] samples exist
#    (first sample ~10 s in, graphicsRun.cpp:975).

# 3. Gate — capture window = whole run (last cumulative sample):
python3 tools/rage-native/inventory_gate.py \
  --tap /tmp/opencode/agc-gate/tap.jsonl \
  --reference-log /tmp/opencode/agc-gate/game.log \
  --window last --out /tmp/opencode/agc-gate/verdict.json
#    exit 0 = PASS; exit 1 = FAIL (verdict.failures[] names the bucket);
#    exit 2 = no reference sample in log / bad input.

# 3b. Or gate a mid-run window (tap started/stopped inside the run):
python3 tools/rage-native/inventory_gate.py \
  --tap /tmp/opencode/agc-gate/tap.jsonl \
  --reference-log /tmp/opencode/agc-gate/game.log \
  --window delta --out /tmp/opencode/agc-gate/verdict.json

# 4. Discovery run (gate completeness failures allowed, residuals still reported):
python3 tools/rage-native/inventory_gate.py --tap tap.jsonl \
  --reference-log game.log --allow-stub-bypass --allow-drops --allow-missing-words
```

Notes: `KYTY_AGC_TAP` path is opened with `fopen(path,"a")` —
delete/truncate the file before a capture you intend to gate.
The scan-ahead counters only exist when submit-ahead scanning is
enabled in the build (no `[kyty-submit-scan]` line = no reference =
exit 2, by design).
