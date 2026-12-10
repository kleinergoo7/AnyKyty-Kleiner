# PRIVATE — SCRUB-REQUIRED BEFORE ANY COMMIT/PUBLICATION

**This document contains guest virtual addresses (VAs) recovered from the
private dump. The main agent must scrub every VA (replace with
`<guest-va>`) and every dump-derived offset before any commit, push, or
publication. Do not commit this file as-is.**

# L3-ENC2 — enclosing engine routines above the 817d / fb3c builder sites

**Status:** implementation-oriented RE only. No renderer code edited, no GPU
run, no tree build by this workstream. Offline Python/Capstone analysis
under `/tmp/opencode/l3enc2/` (`analyze_enc2.py` = consolidated reproducible
script; `dump_windows.py`, `find_funcs.py`, `detail_funcs.py`, `callers.py`,
`callers2.py`, `blocks.py` + `out*.txt` = step outputs), read-only against
`/mnt/hdd/ps5_dump_gta/`.
**Ownership:** this file only (`docs/dev/experimental/l3/ENCLOSING_ROUTINES_2.md`).
**Inputs:** `ENCLOSING_ROUTINES.md` (previous stream, VA-scrubbed),
`ENGINE_FUNCTIONS.md`, run
`/mnt/hdd/anykyty-test/phase8-20261208/gameplay/input-<guest-va>/`
(`builder-trace.jsonl`, `game.log`, `bc-*.txt`).

This stream closes the attribution gap left open in `ENCLOSING_ROUTINES.md`
§3.2/§5.1: the builder-trace run 6768 gives one dominant guest return per
target, and the dump now yields the enclosing function of each return, its
callers, and its argument contract.

## 0. Ranked summary

| Rank | Target | Enclosing routine (guest VA, verified §2) | Callers (dump E8, seg0–6) | Signature (inferred §3/§4) | Best interception (§6) | PM4 eliminated / call (certain part) |
|---|---|---|---|---|---|---|
| 1 | Prefix-sum `817d9d2f8e73938d` | `<guest-va>–<guest-va>` (0xE80 B, 866 insns, 1 ret) — stream translator; stub30 call at `<guest-va>` | 35 E8 sites / 0 E9: 893-pass cluster ×5, `0x933c…` ×3, `0x933d/e…` ×18, grandparent `<guest-va>` ×9 | `(pktctx=rdi, stream=rsi, packed=rdx)`; loops over stream records at `[rbx+r14+0x18]`, emits binds (stub33/34) + dispatch per record | CP hash-gated replacement (already in tree, default-off) **conjoined** with builder-RA tag `<guest-va>` | 5 dw (stub30 packet) per replaced call; binds in same record iteration remain |
| 2 | Visibility `fb3ca6c727da6121` | `<guest-va>–<guest-va>` (0x1470 B, 1184 insns, 1 ret) — elem-array translator; stub39 call at `<guest-va>` | 2 E8 sites, both in grandparent `<guest-va>` (`<guest-va>` edx=1, `<guest-va>` edx=0); grandparent itself has exactly 1 caller (`<guest-va>`, 6-arg call in 893-pass) | `(elems=rdi, ctx=rsi, mode=edx∈{0,1})`; walks elems stride 0x20, args ptr built from elem fields `+0x29c/+0x2a0` | CP hash-gated replacement in `DispatchIndirectThreads` (native module exists, **no integrator yet**) conjoined with builder-RA tag `<guest-va>` | 4 dw (stub39 packet) per replaced call; binds remain |

Both enclosing routines are **generic guest record-stream translators**, not
817d/fb3c-specific passes: each contains 13 / 28 PLT builder calls serving
many shaders (the 817d stub30 site alone fires for ≥10 different shader
addresses in the 6768 trace; the fb3c-enclosing routine's stub30 site at
`<guest-va>` fires 3136× for a different shader). Attribution is therefore
`(builder RA ∧ shader identity)`, never RA alone — this constrains every
design in §6.

## 1. Anchor re-verification (6768 builder-trace)

`builder-trace.jsonl`: 30,879 rows (`direct` 28,982, `indirect_threads`
1,563, `indirect` 334), submit_serial 294–3669.

| Anchor | Rows with that data_addr | Dominant guest_pc | Purity | Rows with that guest_pc |
|---|---|---|---|---|
| 817d shader addr `<guest-va>` | 1,485 | `<guest-va>` (1,471) | 99.06 % | 14,839 (all `direct`; top data `<guest-va>` 5,096, then `<guest-va>` 1,471) |
| fb3c shader addr `<guest-va>` | 542 | `<guest-va>` (538) | 99.26 % | 538 (all `indirect_threads`, all `<guest-va>`) |

Residual rows have `guest_pc=0` (ring miss), consistent with the exact-match
discipline in `EntryGpu.cpp:902-913`.

**Cadence caveat (honest discrepancy):** in this trace file the rows are not
spread ~1/tick. 1,463 of 1,485 817d rows sit at tick 46234 / submit_serial
3639 (ordinals ≥17689), and 532 of 542 fb3c rows likewise; the remaining rows
are at ticks 46245/47648, serials 3652/3666. The `tick` field is sampled at
submit time (`EntryGpu.cpp:776-778`) and serial 3639 is one very large submit
walk (ordinal max 21,639), so **this file alone cannot confirm cadence**.
The ~1/tick (817d) and burst (fb3c) cadences rest on the breadcrumb joins
from earlier runs (`ENGINE_FUNCTIONS.md` §2/§4), not re-derived here. Do not
compute per-second rates from `builder-trace.jsonl` tick fields.

Both returns decode as `E8 <rel32>` +5 in dump seg0 (`<guest-va>–<guest-va>`):
`<guest-va> → <guest-va>` = PLT stub30 (`sceAgcCbDispatch`, op `0x15`, 5 dw);
`<guest-va> → <guest-va>` = PLT stub39 (`sceAgcAcbDispatchIndirect`, op `0x16`,
4 dw). PLT/GOT primitives per `ENCLOSING_ROUTINES.md` §2, re-verified by
`verify_plt.py`-equivalent decode in `analyze_enc2.py`.

## 2. Enclosing-function bounds — verification

Method: CC-run/ud2-preceded prologue candidates before each builder call;
a candidate is accepted only if (a) canonical prologue bytes follow the
padding/trap, (b) single linear Capstone stream from the candidate lands
exactly on the builder call, (c) the stream has exactly one `ret` and no
branch leaving `[start,end)`, (d) `end` is the next CC-run function start.

| Function | Range | Size | Insns | Prologue | Preceding bytes | Rets | Out-branches | Lands on builder call |
|---|---|---|---|---|---|---|---|---|
| 817d-encl | `<guest-va>–<guest-va>` | 0xE80 | 866 | `55 48 89 e5 41 57 41 56 41 55 41 54 53 48 81 ec 88 01 00 00` (push rbp/r15/r14/r13/r12/rbx; sub rsp,0x188) | 9×`CC` | 1 (`<guest-va>`) | 0 | stub30@`<guest-va>` ✓ |
| fb3c-encl | `<guest-va>–<guest-va>` | 0x1470 | 1184 | `55 48 89 e5 41 57 41 56 41 55 41 54 53 48 83 e4 e0 48 81 ec c0 01 00 00` (…; and rsp,-32; sub rsp,0x1c0) | `… call …; 0f 0b` (ud2 trap tail of predecessor) | 1 (`<guest-va>`) | 0 | stub39@`<guest-va>` ✓ |
| Grandparent (fb3c-encl's caller) | `<guest-va>–<guest-va>` | 0x5DF0 | 4853 | same canonical form; sub rsp,0x620 | `0f 0b cc` | 1 (`<guest-va>`) | 0 | lands on both fb3c-encl call sites ✓ |

**Rejected candidate (fb3c):** the nearest CC-run end before `<guest-va>` is
`<guest-va>`, but that address is not a prologue (`cmp byte [rdi+0x5b],1`, a
frameless entry whose own `ret` is at `<guest-va>`, followed by a separate
trap block at `<guest-va>–<guest-va>` and then the grandparent prologue). The
`<guest-va>–<guest-va>` span contains 3 rets and calls *out* to `<guest-va>`;
it is three functions, not one. The accepted fb3c-encl start `<guest-va>` is
preceded by `ud2` (no CC run), which is why the previous stream's CC-only
scan missed it. Likewise for 817d-encl, all CC-run starts further back land
on the call under linear sweep but are separate functions (each followed by
its own ret/padding); only `<guest-va>` satisfies (a)–(d).

No E9 tail-jumps and no RIP-relative lea / aligned qword pointers to either
enclosing start exist in dump segs 0–6 (raw scans in `callers.py`); entry is
exclusively via the E8 sites in §3/§4.

## 3. Target 1 — 817d enclosing routine `<guest-va>`

### 3.1 What it is

A guest command-record translator: it walks a record stream (cursor
`[rbx+r14+0x18]`, advanced per field),classifies each record by header bits
(loop head `<guest-va>`: `ecx=[rax]&0x1f; edx=ecx-4; cmp edx,6; ja …; jmp …`
switch), parses fields into stack slots, emits descriptor binds, then a
dispatch — all per record, in a goto-structured switch (866 insns, 13 PLT
calls: stub33 ×2, stub34 ×4, stub42 ×1, stub30 ×1, stub39 ×1, stub40 ×2,
stub37 ×2).

The 817d-relevant arm (verified bytes, `blocks.py` output):

```
<guest-va>: mov r13d,r12d                                   ; descriptor-set idx
<guest-va>: lea rax,[rip+…]                                 ; pipeline table base
<guest-va>: mov rax,[rax+r13*8]; mov rax,[rax+0x28]
<guest-va>: mov r8d,[rax+0x10]; test r8b,1; je <guest-va>    ; enable gate (bit0)
<guest-va>: mov rdi,[r15]                                   ; builder ctx (cmd buf)
<guest-va>: mov esi,[rbp-0x158]                             ; record field word1 → X
<guest-va>: mov edx,1; mov ecx,1                            ; Y=Z=1 (imm)
<guest-va>: call stub30                                     ; → ret <guest-va> ★
<guest-va>: jmp <guest-va>                                   ; loop head (next record)
```

Record fields are parsed in the class-2 arm (`<guest-va>`): `[rbp-0x158] =
[rax+4]` (qword store), `[rbp-0x1b0] = [rax+8]`, cursor advanced past each;
`edx = bextr(r9d, 0xb05)` gives a sub-count copied to `[rbp-0x140…]`.
The sibling arm at `<guest-va>` reuses the same two fields as a 64-bit
pointer `([rbp-0x1b0]<<32)|[rbp-0x158]` for stub39 — i.e. the translator
routes one record schema to direct dims *or* indirect args by mode.

**A/B descriptor linkage:** the binds for the shader buffers are emitted in
the same record iteration *before* the dispatch arm, indexed by the same
descriptor-set id (`r12d`, from `r13>>16` at `<guest-va>`): e.g.
`<guest-va> call stub33` (`rsi = index+0x240`, `rdx=[rbp-0x188]+idx*4`) and
`stub34` at `<guest-va>/<guest-va>/<guest-va>` (`rsi=[table_entry+0x20]`,
`edx=(byte)[table_entry+0x5c]`), where `table_entry` is reached via
`[rip-table + r12*8]`. The pipeline flag word gating the dispatch (`r8d`)
comes from the same table entry's `[entry+0x28]+0x10`. So the A/B structs
for 817d are bound by stub33/stub34 from table-selected objects in the same
iteration that emits the stub30 dispatch — there is no separate
817d-specific setup code to intercept; the encl routine is the *only*
setup. (Per-field identity of A vs B inside stub33/34 args was not decoded
beyond this; the native replacement does not need it — it reads the bound
descriptors at CP resolution, `prefixScan.h` contract.)

### 3.2 Signature and callers

Entry (`<guest-va>`): saves `rdi→[rbp-0x180]`, `rsi→rbx` (stream),
computes `rdi+0x14→[rbp-0x188]`, `r15=rdx` initially, early-exit if
`(rdx & <guest-va>… )==0` (`and r14,rdx; je <guest-va>`, epilogue at
`<guest-va>`); porting note: `r15` is reloaded from `[rbp-0x180]` before the
record loop (`<guest-va>`), so `rdx` is a packed header/mask consumed at
entry (`r8=rdx>>32` stored `[rbp-0x170]`), not the long-lived ctx.

Caller contexts (35 E8 sites, all backward-aligned-verified in
`callers2.py`; no E9, no pointer refs):

| Caller cluster | Sites | arg setup (sampled contexts) |
|---|---|---|
| 893-pass `0x893a8xx` | 5 (`<guest-va>, 83f, 8dd, 97d, 9e5`) | `rdi=lea[rbp-0x98]` (local pkt ctx), `rsi=[rbp-0xa8]` (= base+0x2a0 stream), `rdx=[rbp-0xb8]` (= `<guest-va> \| tag`) |
| `0x933c4xx` | 3 | same triple (contexts sampled, `cli` artifacts in naive decode rejected) |
| `0x933d/e…` | 18 | same triple |
| Grandparent `<guest-va>` | 9 (`<guest-va> … <guest-va>`) | `rdi=lea[rsp+0x280]`, `rsi=r12` (stream `[rsp+0x100]`), `rdx=[rsp]` / r14 — always immediately before the fb3c-encl calls at the two paired sites |

**Hottest caller:** not directly measurable from builder-trace (it records
dispatch sites, not encl entries; an encl entry may emit 0..many packets).
Dump-site count puts `0x933d/e…` first (18), then grandparent (9). Internal
trace rows per encl dispatch site: stub30@`<guest-va>` 14,839 (all of the
encl's trace-visible emissions; stub39@`<guest-va>` adds 150
indirect/indirect_threads for other shaders; stub33/34/37/40/42 are not
traced). Frequency per target: §1 caveat applies.

## 4. Target 2 — fb3c enclosing routine `<guest-va>` (+ grandparent)

### 4.1 What it is

Elem-array translator with the same shape (28 PLT calls: stub33 ×7,
stub34 ×14, stub30 ×5, stub39 ×2). Entry: early-out if
`[rdi+0x3c]==0 && [rdi+0x5d]==0` fails (`jne <guest-va>` epilogue path);
saves `rbx=rdi` (elem base), `r14=rsi` (builder ctx), `r12d=edx`,
`ecx=[rdi+0x298]→[rsp+0x64]`, `[rdi+0x29c]→[rsp+0x28]`,
`[rdi+0x2a0]→[rsp+0x18]`, `[rdi+0x2a4]→[rsp+0x30]` (loop counter),
`rsi+0x14→[rsp+0x40]`.

The fb3c arm (verified bytes):

```
<guest-va>: mov rbx,[rsp+0x18]; mov eax,[rsp+0x28]
<guest-va>: shl rbx,0x20; or rbx,rax              ; args ptr = elem[+0x2a0]<<32 | elem[+0x29c]
<guest-va>: lea rcx,[rip+…]; mov rax,[rcx+r15*8]; mov rax,[rax+0x28]
<guest-va>: mov edx,[rax+0x10]; test dl,1; je <guest-va>   ; enable gate
<guest-va>: mov rdi,[r14]                          ; builder ctx
<guest-va>: mov rsi,rbx                            ; indirect args ptr
<guest-va>: call stub39                            ; → ret <guest-va> ★ (ACB)
<guest-va>: mov r10,[rsp]; … sub [rsp+0x64],r10d   ; loop accounting
<guest-va>: add rbx,0x20                           ; next elem (32 B stride)
```

Preceding in the same iteration: stub33@`<guest-va>`, stub34@`<guest-va>`,
stub34@`<guest-va>` (descriptor binds, table-indexed by `r12/r15` exactly as
in §3.1), gated by ctx mode byte `[r14+0x5c]==1` and flag word bit0. After
the call the loop decrements `[rsp+0x30]` (from elem `+0x2a4`) and advances
the args pointer by `r10*8` into `[rsp+0x50/+0x58]` — i.e. the args buffer
it dispatches on is **built from elem-array fields by the translator
itself**, stride 0x20 per elem. This resolves the DCB-vs-ACB ambiguity from
`ENCLOSING_ROUTINES.md` §5: fb3c is **ACB stub39** (cmd `<guest-va>`), via
this site, 100 % of its trace rows.

Sibling sites inside the same routine: stub39@`<guest-va>` (348 rows, shader
`<guest-va>`), stub30@`<guest-va>` (3,136 rows, shader `<guest-va>`) — same
routine, other shaders. Again: RA ∧ shader required.

### 4.2 Callers — a closed, paired chain

Exactly 2 E8 sites, both in grandparent `<guest-va>`, structurally identical
except `edx`:

```
<guest-va>: call <guest-va>   (817d-encl: rdi=lea[rsp+0x280], rsi=r12, rdx=[rsp])
<guest-va>: mov rdi,r14(=r13); mov rsi,rbx(=lea[rsp+0x280]); mov edx,1
<guest-va>: call <guest-va>   ★ fb3c-encl (mode=1)
…
<guest-va>: call <guest-va>   (same args)
<guest-va>: mov rdi,r14(=r13); mov rsi,rbx; xor edx,edx
<guest-va>: call <guest-va>   ★ fb3c-encl (mode=0)
```

So in the grandparent, fb3c-encl is phase 2 of a pair whose phase 1 is the
817d-encl call with the *same* local ctx (`[rsp+0x280]`). Which of
`edx=1/0` produces the fb3c stub39 arm is not distinguishable from the trace
(both enter the same routine; the mode word lands at `[rsp+0xc]`/`r12d`
and is restored per iteration) — irrelevant for interception, since the
gate is at the stub39 site + shader hash.

Grandparent's own caller count is **1**: `<guest-va>` in the 893-pass region,
with a full 6-register call (`rdi=rsi, rsi=r10, rdx=r14, rcx=r8d, r8=r15,
r9=r13`), backward-aligned verified. The 893-pass caller function start is
*not* claimed here (multiple prologue candidates `<guest-va> / <guest-va> /
<guest-va>` land on its sites; §7).

Grandparent also emits fb3c-adjacent work itself: stub39@`<guest-va>`
(453 rows, shaders `<guest-va>/<guest-va>`) and stub30 sites at
`<guest-va>` (1,875), `<guest-va>` (1,886), `<guest-va>` (968), `<guest-va>`
(434) rows — this is the pass that surrounds both encl routines.

## 5. Call-graph summary (verified edges only)

```
893-pass caller sites (<guest-va>…<guest-va>)
 ├─×5 ─→ 817d-encl <guest-va> ──stub30@<guest-va>──→ ret <guest-va> ★ 817d (99% purity)
 │            └─────stub39@<guest-va>─────────────→ ret <guest-va> (other shaders)
 ├─×1 ─→ Grandparent <guest-va> ─┬─×9─→ 817d-encl (above)
 │                              ├─×2─→ fb3c-encl <guest-va> ─stub39@<guest-va>→ ret <guest-va> ★ fb3c
 │                              │                         ├─stub39@<guest-va> (other)
 │                              │                         └─stub30@<guest-va> (other)
 │                              └─(own stub30/stub39 sites, other shaders)
0x933c4xx ×3 ─→ 817d-encl      0x933d/e… ×18 ─→ 817d-encl
```

## 6. Interception designs (ranked per target)

### 6.0 Mechanism inventory (what exists today)

- **Builder entry already sees the guest RA.** Host builders
  `Cb/src/Dispatch.cpp:12-15` (`sceAgcCbDispatch`) and
  `Acb/src/Dispatch.cpp:13-20` (`sceAgcAcbDispatchIndirect`) call
  `Agc::Command::TraceDispatch(packet, n, __builtin_return_address(0))`
  (`DispatchTrace.hpp:12-19`, env `KYTY_COMPUTE_DISPATCH_ORIGINS=1`),
  which lands in `AgcDriverRecordComputePacketOrigin_nid_no_patch`
  (`EntryGpu.cpp:1439`) and the builder-origin ring
  (`RecordBuilderOrigin/CaptureBuilderOrigin`, `EntryGpu.cpp:887-913`).
  The 6768 trace *is* this mechanism working. There is **no guest-PC
  breakpoint/hook API in core/kyty** (explicitly noted `EntryGpu.cpp:750-759`;
  grep for breakpoint/watchpoint in `core/kyty` finds only buffer
  watchpoints, `bufferCache.h:812`). No CPU-loop PC interception exists.
- **CP/executor replacement exists for 817d, not yet for fb3c.**
  817d: `renderCompute.cpp:1279+` (`KYTY_PREFIXSCAN_REPLACE`, default OFF;
  shadow oracle `KYTY_PREFIXSCAN_SHADOW`) records the native combined
  preamble+scan (`native_backend/prefixScan.h`) into the real A/B buffers
  and suppresses the guest dispatch, with counted fallbacks.
  fb3c: native ballot-compaction module exists (`native_backend/visibility.h`,
  `kVisibilityGuestShaderHash`) but **nothing in `renderCompute.cpp`
  references it** (grep: only the op-ts comment at `:2185`); the integrator
  obligations (proven live-mask + candidate array, `visibility.h:25-52`)
  are unmet. `DispatchIndirectThreads` (`renderCompute.cpp:2050`) is the
  hook site.
- **PM4 counters** exist (`commandScheduler.h`, per `PM4_COUNTERS.md`);
  deltas below are projections once wired (dispatch-only certain part).

### 6.1 Rank 1 — (b)+(a) CP hash-gated replacement conjoined with builder-RA tag

**Design (both targets).** At CP/executor resolution, replace iff
`shader_hash == target ∧ builder RA == attributed ret ∧ geometry/args
pattern matches`. The RA half is the new bit from this stream: the CP side
can consume the existing builder-origin ring (`CaptureBuilderOrigin` at
`EntryGpu.cpp:902`, exact addr+words match) — the packet reaching CP is the
very packet the builder tagged, so no new plumbing is needed beyond
exposing the capture to the two executor arms (today it is consumed only by
the submit-seam builder-trace walk, `EntryGpu.cpp:962-971`).

- 817d: arm = `RenderExecutor::DispatchDirect` prefixscan gate
  (`renderCompute.cpp:1279`), add `CaptureBuilderOrigin(packet,5)==<guest-va>`
  (via the origin already threaded through `CpOpDispatchDirect`,
  `pm4Handlers.cpp:552-563`) as a *necessary* condition alongside hash.
  Pros: works today in shadow mode for differential proof; RA conjunction
  kills the "same encl site, other shader" false-positive class (§0);
  no guest-code touching. Cons: L2 placement (packet exists by CP time);
  binds emitted by the encl in the same iteration still execute as PM4.
- fb3c: arm = `RenderExecutor::DispatchIndirectThreads`
  (`renderCompute.cpp:2050`), gated on `program.shader_hash ==
  kVisibilityGuestShaderHash` + RA `<guest-va>` + proven live-mask/candidate
  inputs per `visibility.h` proofs; until proofs exist, ship the gate in
  **shadow/log-only** mode (count would-be replacements, run guest).
  Pros: same attribution safety; the encl-site RA also guarantees the
  args-pointer provenance (elem-built, §4.1). Cons: native module replaces
  only Loop-C compaction — sentinel walk/gather stay guest, so the
  integrator must supply staged candidates (the hard part, unchanged);
  without that, (b) is a logging gate only.

**PM4-elimination estimate (certain part):** 817d −5 dw & `pm4_dispatches−1`
(`native_dispatches+1`) per replaced call — the stub30 packet
(header+XYZ+modifier). fb3c −4 dw per replaced call — the stub39 packet
(header+addr_lo+addr_hi+modifier, `Acb/src/Dispatch.cpp:18`). Bind packets
(stub33/stub34 in the same encl iteration) are **not** eliminated by (b);
uploading their sizes needs the stub33/34 host `GetSize` decode (not done
here). At the §1 upstream cadences this is ~1 dispatch/tick (817d) and
bursts of 2–7 (fb3c) — wedge-risk reduction, not throughput.

### 6.2 Rank 2 — (a) Shim-builder entry suppression (true pre-PM4, no CP needed)

**Design (minimal mechanism).** In the two host builders
(`Cb/src/Dispatch.cpp:12`, `Acb/src/Dispatch.cpp:13`), before `Emit`:
if `callerReturn == attributed ret ∧ dims/args pattern`, do not emit;
instead enqueue a native-op request into a side queue that the submit seam
(`SubmitDescriptor`/`TapSubmit`, `EntryGpu.cpp`) drains in stream order.
The encl call sites ignore the builder return value (`rax` dead after
`<guest-va> jmp`; fb3c site reloads `r10` from stack), so suppressing the
write does not corrupt guest registers.

Pros: packet never enters the guest cmd buffer — genuine pre-PM4
elimination (−5/−4 dw *and* the CP never sees it); RA is available
natively at exactly this point; ordering queue can be keyed by
submit_serial.
Cons: (i) builder entry does **not** know the shader hash (binds are
earlier packets in the same buffer; reading them back is fragile) — gate
must be RA∧dims/args-pattern only, which §0 shows is *insufficient* alone
(same site, other shaders with 1×1×1 dims exist — e.g. 817d-encl stub30
serves 10+ shader addrs at this one RA). Mitigation: use (a) only as the
*tagging/drop* layer under (b)'s hash proof at submit-drain time, i.e.
(a) records "candidate drop at stream position P", (b) confirms hash when
the submit walk reaches P. (ii) Drop-and-requeue must be ordered against
binds/submits in the same buffer — new ordering code in the shim, the
risk this design was ranked below (b) for. (iii) If the side queue
overflows, fallback is "emit normally" (safe) but must be counted.

**PM4-elimination if it works:** same −5/−4 dw per call as (b), plus the
CP dispatch parse/skip-path cost; no additional packet savings (binds
still emitted by guest encl code).

### 6.3 Rank 3 — (c) Guest-PC hook on the enclosing routine (true L3, no infra)

No guest-PC breakpoint/hook API exists (§6.0). Minimal mechanism would be:
a breakpoint table consulted in the CPU execute loop on encl-entry PCs
(`<guest-va>`, `<guest-va>`) — but encl entry alone cannot decide drop
(§4.2: fb3c-encl serves ≥3 shaders; 817d-encl ≥10), and a hook at the
*builder callsite inside* the encl (`<guest-va>`/`<guest-va>`, step-over
patched `call` with fabricated return) is strictly more invasive than
(a) for the same effect, plus per-build VA stability proof (§11-C5) and
emulator-loop perf risk. **Not recommended** unless (a)+(b) prove
insufficient; if ever built, hook the two builder callsites, never the
PLT stubs (88/21 shared sites), and gate on the record fields already in
registers/stack at those sites (§3.1/§4.1 layouts above).

### 6.4 Ranking rationale (one line each)

(b) ships now with proof machinery and RA-safety; (a) is the genuine
pre-PM4 placement but needs an ordering side-queue and still needs (b)'s
hash for safety; (c) has no substrate. **Do (b) first, (a) as its
tagging layer, (c) never (this build).**

## 7. Limits, rejected hypotheses, open items

- **Rejected:** fb3c-encl = `[<guest-va>,…)` (three functions conflated,
  §2); 817d-encl extended to earlier CC starts (separate functions);
  wrapper-tail-jmp hypothesis from `ENCLOSING_ROUTINES.md` §3.2 for these
  two targets — neither ret is a tail-jmp return (both are plain `E8+5`
  inside their encl; the verified tail-jmp stub30 site is `<guest-va>`,
  unrelated to 817d in this trace).
- **893-pass function start unclaimed:** candidates `<guest-va>`,
  `<guest-va>`, `<guest-va>` all land on its encl-calling sites; boundaries
  need the §2 (a)–(d) treatment before claiming. Not load-bearing: all
  edges above it are site-verified.
- **Encl entry frequency unmeasured** (trace records dispatch sites only).
  A one-line builder-trace extension (record encl-entry hits via the same
  RA at stub33 sites inside encls, or a counter at the two encl entries in
  shadow mode) would close it; until then "hottest caller" is dump-site
  count, labeled as such.
- **Which fb3c-encl caller (edx=1 vs 0) emits fb3c** is unresolved and
  immaterial (§4.2).
- Stub33/stub34 packet sizes not decoded this stream → bind-elimination
  arithmetic deferred (§6.1).
- Trace cadence discrepancy (§1) unresolved within this stream's inputs.

## 8. Next implementation step per target (concrete)

**817d (do first, smallest step):** in `DispatchDirect`
(`renderCompute.cpp:1279` gate), add the builder-RA conjunction
(`CaptureBuilderOrigin == <guest-va>`, exposed from `pm4Handlers.cpp:552`
packet span) to the existing `KYTY_PREFIXSCAN_REPLACE` gate, keeping
shadow sampling. Success metric: `[prefixscan-replace]` replaced_ops
counts only RA-matching dispatches; PM4 counter `native_dispatches`
delta = replaced count, `pm4_dispatches` −5 dw each. No new native code.

**fb3c:** add a log-only gate in `DispatchIndirectThreads`
(`renderCompute.cpp:2050`): on `program.shader_hash ==
kVisibilityGuestShaderHash`, record (RA via builder ring, args_addr,
would-be-live-mask provenance) and count; run guest. This proves the RA
conjunction fires 1:1 with fb3c at CP resolution and collects the
integrator proofs `visibility.h` demands (staged candidates + live mask).
Only then flip to replacement. Do not start with builder-side suppression
(§6.2 ordering risk) until this gate has a clean shadow run.

**Both:** one gameplay run with `KYTY_BUILDER_TRACE=1
KYTY_COMPUTE_DISPATCH_ORIGINS=1` + the two log gates, joined by
submit_serial, is the acceptance evidence (expected: RA∧hash co-fires
exactly on the §1 rows).

## 9. Evidence pointers

- Reproducible script: `/tmp/opencode/l3enc2/analyze_enc2.py` (bounds +
  callers + trace stats; run: `python3 analyze_enc2.py [dump] [trace]`,
  prints the §0/§2/§3 tables). Step scripts/outputs:
  `/tmp/opencode/l3enc2/{dump_windows,find_funcs,detail_funcs,callers,callers2,blocks}.py`,
  `out_{windows,funcs,detail,callers,callers2,blocks,final}.txt`.
- Trace: `input-<guest-va>/builder-trace.jsonl` (30,879 rows);
  `game.log` `[cp-origin]` lines (`cmd=<guest-va> caller=<guest-va>` ×32,
  `cmd=<guest-va> caller=<guest-va>` ×1 in the capped 1000-capture summary).
- Code: `Cb/src/Dispatch.cpp:12`, `Acb/src/Dispatch.cpp:13`,
  `Command/include/DispatchTrace.hpp:12`, `KytyShim/src/EntryGpu.cpp:750-913,1439`,
  `pm4Handlers.cpp:552`, `renderCompute.cpp:1279,2050`,
  `native_backend/prefixScan.h`, `native_backend/visibility.h`.
- Prior: `ENCLOSING_ROUTINES.md` §2–§6 (superseded where §4/§5 of that doc
  guessed DCB-vs-ACB and wrapper paths — now resolved to ACB/encl sites
  above), `ENGINE_FUNCTIONS.md` §2/§4 (shader semantics, unchanged).

## 10. ENC-IMPL Phase 1 — shadow token mechanism (implemented, unbuilt)

**Status:** implemented uncommitted in exactly three code files +
this section. **No build was run by this workstream** (main builds);
compile correctness is by inspection only (see §10.8 for the specific
inspection points). **No PM4 suppression anywhere in Phase 1:** the guest
packet is always emitted and executed exactly as before.

| File | Change |
|---|---|
| `core/libs/prx/libSceAgc/Cb/src/Dispatch.cpp` (stub30 builder only) | After the unchanged `Emit`+`TraceDispatch`, when `KYTY_L3_BUILDER_SHADOW=1`, groups are 1×1×1, and the guest RA (computed in-frame) == `<guest-va>` (private const, same value as `kPrefixScanDominantBuilderRa`), mint via weak `AgcDriverL3BuilderShadowRecord_nid_no_patch(packet, RA, derived_data_addr, x, y, z)` |
| `core/libs/prx/libSceAgcDriver/KytyShim/src/EntryGpu.cpp` | Token ring + gates + counters; extern-C record/consume/counters APIs; stamp hook in `BuilderTraceWalk::NoteDispatch` (submit seam, after `CaptureBuilderOrigin`+`Push` release their locks) setting `(submit_serial, ordinal)` by exact packet address for RA∧data_addr-matching direct dispatches |
| `core/kyty/graphics/host_gpu/renderer/renderCompute.cpp` (817d region only) | Additive block immediately before the prefix-scan block in the `DispatchDirect` record lambda: for `shader_hash == kPrefixScanGuestShaderHash && rt_pass == 0`, pops one token FIFO and logs alignment. The prefix-scan shadow/replace blocks below it are byte-untouched. `DispatchIndirectThreads` is deliberately not touched (817d enters via stub30/Direct; that arm is fb3c territory) |

### 10.1 Token format

```cpp
struct L3ShadowToken {              // EntryGpu.cpp, ring of 4096
    uint64_t packet_addr;           // guest VA of the 5-dw stub30 packet
    uint64_t caller_return;         // builder RA (private const gate)
    uint64_t data_addr;             // builder-derived shader guest address
    uint64_t builder_seq;           // monotonic mint sequence (gaps = drops)
    uint64_t submit_serial;         // builder-trace serial, 0 = unstamped
    uint32_t ordinal;               // builder-trace ordinal-in-submit
    uint32_t stamped;               // 1 once stamped at the submit seam
    uint32_t groups[3];             // thread groups (1,1,1 by construction)
};
```

Required fields `{submit_serial, ordinal, data_addr, RA}` are all present;
`packet_addr` exists only to bind the stamp at the submit seam;
`builder_seq` makes FIFO order auditable when mint drops occur.

### 10.2 Builder-side `data_addr` (and the module-registry question)

The stub30 builder does **not** receive `data_addr` as an argument (args
are ctx + XYZ + modifier). It is derived by a bounded forward PM4 parse of
`buffer->bottom..packet` tracking the last `SET_SH_REG` `COMPUTE_PGM_LO/HI`
writes, mirroring `EntryGpu.cpp`'s builder-trace walk and
`pm4Handlers.cpp`'s decode bit-for-bit (LO → bits 8..39, HI byte → bits
40..47; `SET_SH_REG_IND`/`CLEAR_STATE`/`R_CONTEXT_STATE` reset to
unresolved; malformed/non-type-3/oversized (>2^20 dw) prefix → 0). Scan
cost is paid only for RA∧1×1×1∧env calls.

**No module-registry lookup API is reachable from this guest-side TU**
(host `PipelineCache`/`ShaderGetMappedData` state belongs to the renderer;
the established cross-boundary pattern is the `*_nid_no_patch` extern-C
calls, which carry no registry). The lookup-preferred design therefore
splits the proof: builder gate = RA ∧ derived `data_addr`; the
authoritative registry check happens CP-side, where the resolved
`program.shader_hash` (result of resolving `cs_regs.data_addr` through
the pipeline cache) and the live `cs_regs.data_addr` itself are compared
against the token (§10.4). Any constant-based gate is thus only a mint
filter, never the correctness proof.

Expected-address handling: default private const `0xa8f5600` (run-6768
cluster, re-verified this stream by counting `builder-trace.jsonl`:
that RA serves ≥20 `data_addr` clusters, `0xa8f5600` ×1471 — RA alone
would mint mostly wrong-shader tokens, which is exactly why the
data_addr conjunct is load-bearing). `data_addr` may vary per run/ASLR:
override at runtime with `KYTY_L3_BUILDER_SHADOW_DATA_ADDR=<addr>`
(parsed `strtoull` base 0, read once in EntryGpu). Wrong override →
`rejected_addr` counter rises and no tokens mint (fail-visible, safe).

### 10.3 Threading analysis

- **Mint (guest builder threads, possibly several):** `try_lock` on the
  token mutex; contention or a full ring (4096) drops + counts, never
  blocks the guest thread — same discipline as `BuilderTraceState::Push`.
- **Stamp (submit thread, `TraceBuilderDispatches`):** blocking lock, but
  the critical section is a bounded scan of queued tokens (≤4096) and it
  is taken *sequentially after* the builder-origin/trace locks are
  released — the token mutex is never nested inside any other EntryGpu
  lock, and no other lock is taken while holding it. No lock-order cycle
  exists (token mutex is a leaf).
- **Consume (CP/renderer thread, serialized by the executor):** blocking
  lock for one FIFO pop; logging happens after the API returns (lock not
  held). This thread may wait at most one stamp scan.
- **Memory visibility:** all ring fields are written/read under the mutex;
  counters are relaxed atomics. Timeline per token is
  mint (guest thread) → stamp (submit seam, same guest thread that
  submits) → consume (renderer thread): happens-before is established by
  the submit→executor submission path that already orders packet
  execution, plus the mutex on the ring itself. Packet-address reuse
  across submits is handled by stamping the *oldest unstamped* queued
  token with that address only.
- **Scan race (accepted, documented):** the builder parse reads
  `bottom..packet` of a buffer its own thread is emitting into; a
  same-buffer concurrent emitter would already race `Emit`'s cursor.
  Torn reads degrade to unresolved/dropped tokens (counted), never to a
  wrong match, because the CP side re-proves hash∧RA∧data_addr.

### 10.4 CP-side consumption and alignment proof

At the existing 817d gate (before, and independent of, the prefix-scan
block; `rt_pass==0` so generic/RT check passes don't double-consume) the
consumer pops one token per 817d-hash dispatch and classifies:

```
[l3-shadow-token] match seq=… serial=… ordinal=… token_data=0x… cp_data=0x…
    token_ra=0x9330eb6 cp_ra=0x9330eb6 hash=0x817d9d2f8e73938d groups=1x1x1 …
[l3-shadow-token] MISMATCH reason=unstamped|data_addr|builder_ra|dims seq=… …
[l3-shadow-token] empty-queue cp_data=… cp_ra=… …        (no token queued)
[l3-shadow-token] summary matched=… mismatched=… empty=… minted=… dropped=…
    rejected_addr=… unresolved=… stamped=…                (every 256 pops)
```

A `match` requires **all of**: token stamped, `token_data ==
cs_regs.data_addr` (live CP shader address), `token_ra ==
ComputeDispatchTrace::current.caller_return != 0`, groups 1×1×1, under
`program.shader_hash == 817d…` (the gate itself). Match logs are sampled
(first 16, then every 64th); mismatches/empties (first 64, then every
64th per class) are the interesting signal and must trend to zero —
any persistent nonzero class falsifies ordinal alignment for that
class (see §10.6 limitations) and blocks Phase 2.

### 10.5 Phase 2 suppression design (design only, not implemented)

**Tier A (recommended first suppression; submit-seam drop):** builder
stays emit-always but records the token request as now; at the
submit-drain injection point — `EntryGpu::SubmitDescriptor`, between
`TraceBuilderDispatches` (stamp+validate) and `Submit(commands)` — the
host validates `RA ∧ data_addr ∧ packet-words ∧ ordinal` for tokens in
this submit, **acks** them (`stamped→acked`, atomic state byte in the
token, set under the token mutex), and drops the 5-dw packet by
submitting a host-owned patched copy of the span with that packet
excised (guest buffer untouched; on any validation failure the packet
is left in place — safe fallback, counted). CP consumption then records
the native combined op unconditionally-by-token at the dispatch point.

**Exact synchronization:** ack happens-before CP execution of that
submit through the normal submit→scheduler→executor path (the ack is
written before `Submit()` enqueues the stream; consumers only run
afterwards). No spinning and no guest-thread waiting is involved — the
builder never waits for an ack in Tier A. Token state machine:
`minted → stamped (submit walk) → acked (submit drain) → consumed`
(CP pop; acked-but-unconsumed at shutdown is logged, not acted on).

**Ordering vs surrounding binds:** the stub33/stub34 binds emitted by
the enclosing routine in the same record iteration are separate stream
packets and are not touched; excision removes exactly the stub30
packet's 5 dw at its ordinal position, and the native op is recorded
into the same Vk command buffer at the same CP stream position — so
binds-before remain before, binds-after remain after, and the deferred
barrier/bookkeeping in `DispatchDirect` is unchanged. Per-call deltas
when Tier A works (PM4_COUNTERS.md §1/§4 wiring assumed):
`pm4_dispatches −1`, `native_dispatches +1`, guest stream −5 dw;
submits unchanged (the block is not submit-sole-op).

**Residual Tier-A risk (honest):** the data-dependent prefix-scan gates
(magic pair, host-verified count, segment identification) are evaluated
CP-side *after* the packet has been excised; a CP-side gate failure
then has no guest packet to fall back to. Mitigation required before
enabling: Phase-1 shadow must first show `rejected_addr=unresolved=
dropped=0` and mismatch-free alignment over a full gameplay run, and
Tier A must keep the sampled-shadow oracle (every 64th still executes
guest) so a gate regression is caught as oracle mismatch, not silent
corruption. **Tier B (true builder-level drop, packet never generated)**
is only admissible after Tier A is clean over multiple runs, with the
same oracle; its ack is by construction retrospective (the builder
predicts from RA∧data_addr∧dims; the submit-drain ack is an audit that
can only alarm, not undo) — that asymmetry is why Tier A ranks first.

### 10.6 Validation recipe (main agent / gameplay run)

Env (all four; shadow independent of prefix-scan envs):

```
KYTY_L3_BUILDER_SHADOW=1 KYTY_BUILDER_TRACE=1 KYTY_COMPUTE_DISPATCH_ORIGINS=1
KYTY_PREFIXSCAN_SHADOW=1            # optional live oracle, unchanged semantics
# KYTY_L3_BUILDER_SHADOW_DATA_ADDR=0xa8f5600   # only if the run's cluster differs
```

Single gameplay run, then check:

1. `game.log`: `[l3-shadow-token] match …` lines appear from the first
   817d ticks; `token_ra == cp_ra == 0x9330eb6`,
   `token_data == cp_data`, strictly increasing `(serial, ordinal)`.
2. `builder-trace.jsonl` join: every matched `(serial, ordinal)` equals
   the trace row with `data_addr=0xa8f5600` and `guest_pc=0x9330eb6` at
   that ordinal. **Zero `guest_pc=0` surprises expected** for 817d rows
   (the §1 ring-miss residual was ~1% in run 6768; any 817d row with
   `guest_pc=0` must show up correspondingly as one `unstamped`
   mismatch, 1:1 — a mismatch count exceeding the `guest_pc=0` row
   count is a mechanism bug, not trace noise).
3. `[l3-shadow-token] summary`: `dropped=0`, `unresolved=0`,
   `rejected_addr=0`, `minted == stamped == matched (+mismatched
   explained)`, `empty=` stable at 0 after warmup.
4. Counters unchanged vs a shadow-off run: `[kyty-pm4-elim]` deltas
   zero attributable to this mechanism (Phase 1 suppresses nothing;
   `pm4_disp`/`native_disp` move only if `KYTY_PREFIXSCAN_*` is also
   on, via the pre-existing blocks).
5. Zero-off sanity: `KYTY_L3_BUILDER_SHADOW` unset → no
   `[l3-shadow-token]` lines, builder/CP behavior identical to before.

### 10.7 Limits of the Phase-1 mechanism (known, by design)

- Consumption is anchored in the `DispatchDirect` record lambda: an
  817d dispatch taken by the thin/meta paths earlier in `DispatchDirect`
  or lost to the pipeline-missing early return inside the lambda never
  pops a token (FIFO then drifts; visible as `empty-queue`/late
  mismatches, which is the Phase-1 diagnostic working as intended).
- FIFO assumes builder emission order == CP execution order. Multiple
  guest queues emitting 817d candidates concurrently would interleave
  mints; the stamp `(serial, ordinal)` in every log line makes any
  reordering directly observable.
- Forward-scan derivation assumes `buffer->bottom` is the start of the
  current generation's stream; ring-reused buffers that don't restart
  at `bottom` yield unresolved (counted), not wrong tokens.
- `submit_serial`/`ordinal` exist only when `KYTY_BUILDER_TRACE=1`
  (the submit walk that stamps them); shadow-on/trace-off runs log
  `reason=unstamped` — recipe requires both envs.

### 10.8 Risks / inspection notes for the integrating build

- **Not built by this workstream.** Main must build; watch specifically:
  (i) weak extern-C declaration syntax in Cb/renderCompute under the
  MinGW-clang/GCC toolchains (null-address pattern mirrors existing
  DLL-stub needs; EntryGpu provides the strong definitions, DllHost.cpp
  intentionally does not — weak+null-check covers DLL mode and the
  libSceAgc unit tests without editing unowned files);
  (ii) `PRIx64` format concatenation in the new LOGF lines (same pattern
  already used at the 817d probe in this function);
  (iii) the private RA const then existed in three places
  (`prefixScan.h kPrefixScanDominantBuilderRa`, EntryGpu
  `L3ShadowBuilderRa`, Cb `kL3ShadowBuilderRa`) — keep in sync on any
  guest rebase; a drift shows up as `rejected_ra`, never silently.
  (Correction 2026-12-10, DISPATCH-FIX/DOC-SWEEP: the Cb
  `kL3ShadowBuilderRa` copy was deleted — unused, zero code uses —
  and the Cb mint has been record-all since TOKEN-DERIVE, recording
  RA as-is; the const now lives only in `prefixScan.h` and EntryGpu.
  The "three places" above is the section-10.8-era state.)
- The concurrent fb3c workstream's `visibility.h` include in
  `renderCompute.cpp` was present in the working tree during this
  implementation and was not touched.

## 11. ENC-PHASE2 Phase 2 — Tier-A suppression prep (implemented unbuilt, DEFAULT OFF, excision deferred)

**Status:** implemented uncommitted in exactly two code files + this
section. **No build was run by this workstream** (main builds; compile
correctness by inspection only, §11.6). **No packet is suppressed by
anything in this section:** the guest span is handed to the executor /
`FrameRecorder` byte-identical in every env combination
(`suppress_applied`/`suppressed` is 0 by construction). What is shipped
is the ack/plumbing half of §10.5 Tier A plus a log-only submit-drain
decision; span excision itself is **deferred to main** for the four
reasons in §11.2. `renderCompute.cpp` was read-only for this
workstream and is untouched; the additive render-graph block in
`EntryGpu.cpp` (another workstream) is untouched (the Phase-2 drain
call is inserted after it, changing no lines of it).

| File | Change |
|---|---|
| `core/libs/prx/libSceAgcDriver/KytyShim/src/EntryGpu.cpp` (token/submit-seam regions only) | `KYTY_L3_BUILDER_SUPPRESS` gate (`L3SuppressRequested`/`L3SuppressEnabled`); token field `ra_conjunction`; bounded CP ack registry keyed by `(submit_serial, ordinal)` (kind 1 written inside the existing CP-consume entry point, kind 2 via new strong `AgcDriverL3BuilderShadowAck_nid_no_patch` for main to call from `renderCompute.cpp`); per-reason fallback counters + throttled `[l3-suppress]` logs; `TraceBuilderDispatches` now returns the stampable candidates its walk captured; `SubmitDescriptor` calls log-only `L3SuppressDrainDecide` after the trace walk and render-graph record, before guest accept. Span/descriptor construction unchanged |
| `core/libs/prx/libSceAgc/Cb/src/Dispatch.cpp` | Comment only. The builder deliberately does **not** read `KYTY_L3_BUILDER_SUPPRESS`; `Emit`+`TraceDispatch`+mint are byte-identical Phase-1 behavior in every env combination (Tier A: builder-side emission unchanged, §10.5) |

### 11.1 What is implemented vs deferred

Implemented (this workstream):

- **Gating plumbing.** `L3SuppressEnabled() = (KYTY_L3_BUILDER_SUPPRESS=="1")
  && (KYTY_L3_BUILDER_SHADOW=="1")`, exact-string cached bools read once
  (same pattern as Phase 1). There is no other enable path: no
  config-file key, no `!= "0"` semantics, no partial-credit parse.
- **Stamp-time RA conjunction record.** `L3ShadowStampToken` now also
  stores `token.ra_conjunction` (trace `guest_pc == L3ShadowBuilderRa`
  at the dispatch that stamped it), and `BuilderTraceWalk` captures a
  `L3StampedCandidate {packet_addr, submit_serial, data_addr, ordinal,
  ra_ok, stamped_ok}` per stampable 817d dispatch (only collected when
  suppression was requested, so shadow-only runs allocate nothing).
  `TraceBuilderDispatches` returns these candidates (empty on
  trace-off/file-failure/exception — exception path also drops
  pre-failure candidates, Phase-1 flush behavior unchanged).
- **Token ack registry.** 8192-slot bounded hash table in
  `L3ShadowState`, keyed by `(submit_serial, ordinal)`, guarded by the
  existing token-ring mutex (leaf lock; insert under the consume lock,
  lookup under the drain lock, logging always after unlock). Entries
  survive token pop/clear. `kind=1`: written by
  `L3ShadowConsumeToken` when a **stamped** token is popped — i.e. the
  existing `renderCompute.cpp` 817d gate reached its consume call
  (`program.shader_hash == 817d…`, `rt_pass==0`). Honest limit:
  `kind=1` does **not** prove the §10.4 classification matched
  (data/RA/dims are checked in `renderCompute.cpp` *after* the consume
  call returns) and does **not** prove a native op was recorded
  (`TryPrefixScanAtDispatchSite` runs later still) — neither outcome is
  returned to `EntryGpu.cpp`, and that file is read-only here.
  `kind=2`: reserved for main, via new strong
  `AgcDriverL3BuilderShadowAck_nid_no_patch(serial, ordinal, seq,
  data_addr)`, to be called from `renderCompute.cpp` only after
  **both** a §10.4 match **and** a recorded native op. No caller exists
  in this workstream. The drain accepts `kind>=1` for the
  would-suppress *log*; since execution never changes here, the
  kind-1/kind-2 distinction is bookkeeping main must tighten (require
  kind 2) before enabling excision.
- **Submit-drain decision (log only).** `SubmitDescriptor`: `TapSubmit`
  → `TraceBuilderDispatches` (stamp + candidates) → render-graph
  record (untouched) → `L3SuppressDrainDecide(candidates)` →
  `commands` span → `Submit`/`FrameRecorder` unchanged. Per candidate
  the drain re-reads the queued token and the ack registry under the
  token mutex and requires **all** of, in precedence order:
  (1) suppress env on, (2) shadow env on, (3) token still queued for
  `(serial, ordinal)` (else `unstamped` if the stamp itself failed, or
  `token_gone` if it stamped then vanished), (4) `token_data ==
  expected 817d data_addr` in **both** the ring token and the
  trace-walk capture (else `data_addr`), (5) RA conjunction present:
  `candidate.ra_ok && token.ra_conjunction && token.caller_return ==
  <guest-va>` (else `ra_conjunction_missing`), (6) CP ack recorded for
  `(serial, ordinal)` (else `no_cp_ack`). All-pass logs
  `[l3-suppress] would-suppress … suppressed=0 kept=guest
  excision=deferred`; any failure logs `[l3-suppress] fallback
  reason=<…>` and keeps the guest packet (always). Logs throttled
  (first 16 per class, then every 64th; `[l3-suppress] summary` every
  256 decisions). With zero candidates in a submit, only
  configuration doubt is counted (`shadow_off` if shadow off,
  `trace_off` if builder-trace off or its file failed to open); a
  trace-on submit with no 817d candidate needs no decision and counts
  nothing.
- **Counters.** `suppress_would`, `suppress_applied` (never
  incremented here), and per-reason fallbacks
  `shadow_off/trace_off/unstamped/data_addr/ra_conjunction_missing/
  no_cp_ack/token_gone`, all relaxed atomics in `L3ShadowState`,
  surfaced in the summary line alongside Phase-1
  `minted/stamped/consumed`.

Deferred to main (explicitly **not** implemented, §11.2): excising the
5-dw packet from a host span copy; kind-2 ack wiring in
`renderCompute.cpp`; scheduler lifetime for any host copy; the
§10.5 sampled guest-oracle policy for excised runs.

### 11.2 Why excision is deferred (four inspection findings)

1. **Causality (load-bearing).** The prompt's Tier-A order — drain
   consults CP acks, then excises — cannot fire for a token of the
   *same* submit: `SubmitDescriptor` stamps the token, then
   `Submit()` enqueues the span, and only then does the CP consume the
   token and write any ack. At drain time every fresh candidate
   therefore correctly logs `fallback reason=no_cp_ack`. Ack-gated
   same-submit excision would require deferring/blocking the submit
   until CP execution (no such offer at this seam; blocking would
   deadlock the pipeline that runs the CP) or the §10.5 alternative:
   a **pre-CP** validation ack at drain (`RA ∧ data_addr ∧
   packet-words ∧ ordinal`, native op then recorded
   unconditionally-by-token CP-side) — which re-opens §10.5's residual
   risk (a CP-side gate failure after excision has no guest packet to
   fall back to) and needs the shadow-oracle policy decided by main.
2. **Span lifetime.** `GuestGpu::Submit`/`SubmitCompute`
   (`graphicsRun.cpp`) store the span pointer in an async
   `Submission`; a host-owned excised copy must outlive async
   execution, i.e. needs scheduler-owned lifetime — outside this
   workstream's ownership (`graphicsRun`/`commandScheduler`).
3. **Split/recorder paths.** `Submit()` (EntryGpu) EOP-flip-splits the
   span by offsets (`FindEopFlipPoints`) and the `FrameRecorder`
   branch submits via the original `Packet` descriptor; an excised
   span changes flip offsets/lengths and must be threaded through
   both — not a local edit at this seam.
4. **Indirect inners.** Trace-walk ordinals flatten `INDIRECT_BUFFER`
   inners; a stamped packet may live in an inner guest buffer that is
   not part of the outer span at all. Excising it means copying guest
   indirect memory and rewriting the pointer — a different mechanism
   than an outer-span copy, and unsafe to improvise here.

### 11.3 Gating truth table

`SUPPRESS` = `KYTY_L3_BUILDER_SUPPRESS=="1"`,
`SHADOW` = `KYTY_L3_BUILDER_SHADOW=="1"` (exact, cached at first read).
`TRACE` = `KYTY_BUILDER_TRACE=="1"` with its file open (stamping —
Phase 1 and Phase 2 alike — happens only inside the trace walk).

| SUPPRESS | SHADOW | TRACE | Builder emits+mints | Tokens stamp | CP consume+ack(kind1) | Drain decision | Guest span submitted |
|---|---|---|---|---|---|---|---|
| off | any | any | Phase-1 (mint iff SHADOW) | iff TRACE | pop iff SHADOW; ack iff SUPPRESS∧SHADOW | not evaluated (single cached-bool return, zero logs/counters) | untouched |
| on | off | any | Phase-1 (no mint: shadow off) | no (no tokens) | no (gated shadow-side too) | `fallback reason=shadow_off` counted per submit with no candidates* | untouched |
| on | on | off | mint | **no** (serial stays 0) | pop yields unstamped; no ack inserted | `fallback reason=trace_off` per submit* | untouched |
| on | on | on | mint | yes | pop→ack kind1 (stamped only) | per-candidate §11.1 checks; fresh tokens ⇒ `no_cp_ack`; all-pass ⇒ `would-suppress` log only | untouched (**suppressed=0 always**) |

\* counted once per submit (per-candidate counting is impossible: with
shadow/trace off no candidate can be produced). Default (nothing set)
is row 1: Phase-1 behavior is byte-identical, including zero added
logging — the new code paths are behind the cached
`L3SuppressRequested()` check, and candidate collection itself is
skipped unless suppression was requested.

### 11.4 PM4-elimination accounting (no double count)

This workstream adds **no** counter movement to the PM4/native
accounting, by construction:

- Suppression *decisions* here never call
  `CommandScheduler::NoteNativeDispatch` (declared in
  `commandScheduler.h`, defined in `commandScheduler.cpp` — neither
  owned here, neither touched). The drain is log-only and the guest
  dispatch still runs CP-side, so `pm4_dispatches` is incremented
  exactly as in Phase 1 for every 817d packet (excised or not: there
  are no excised packets yet).
- `native_dispatches` continues to move **only** where the existing
  CP-side code already calls `NoteNativeDispatch` on a recorded
  native op (the prefix-scan shadow/replace paths in
  `renderCompute.cpp`/`renderThin.cpp`, driven by
  `KYTY_PREFIXSCAN_*`, unchanged semantics). A Phase-2
  `would-suppress` log line is **not** a native dispatch and must
  never be joined 1:1 against `native_dispatches` deltas.
- When main implements excision, the accounting rule is: the excised
  packet contributes `pm4_dispatches −1` (it never reaches CP) and
  the CP-recorded native op contributes `native_dispatches +1`
  **through the existing CP `NoteNativeDispatch` call in the
  replacement path** — exactly once, at CP record time, never at
  drain time. The drain's `would-suppress`/`suppressed` counters are
  decision telemetry only; wiring `suppressed` into
  `NoteNativeDispatch` at drain time would double-count (once at
  drain, once at CP record) and is explicitly forbidden by this
  design. `suppress_applied` likewise stays a decision counter, not
  a scheduler counter.

### 11.5 Validation recipe (main agent; run 6791 evidence first)

**Prerequisite — do not test suppression before this passes.** Run
6791 (fixed strong-symbol build, Phase-1 recipe §10.6:
`KYTY_L3_BUILDER_SHADOW=1 KYTY_BUILDER_TRACE=1
KYTY_COMPUTE_DISPATCH_ORIGINS=1`) must first show, over a full
gameplay run: `[l3-shadow-token] summary` with **`matched>0`** (and
ideally `minted == stamped == matched`, `empty` stable at 0 after
warmup, `unresolved=dropped=rejected_addr=0`; any residual
`guest_pc=0` trace rows must account 1:1 for `unstamped` mismatches
per §10.6). Runs 6786/6787 (`matched≈0`, empty-queue dominated, mint
was weak-symbol-null then) are **not** evidence for Phase 2. If 6791
shows `matched=0`, stop: the Phase-1 alignment (§10.4/§10.7 limits)
is falsified for this build and Phase-2 plumbing results would be
meaningless noise.

Then, single gameplay runs, in order:

1. **Off sanity (rollback baseline):** no Phase-2 envs →
   zero `[l3-suppress]` lines; `[l3-shadow-token]` and PM4 counters
   identical to 6791.
2. **Suppress-only:** `KYTY_L3_BUILDER_SUPPRESS=1` alone (shadow off)
   → only throttled `fallback reason=shadow_off` lines; gameplay/PM4
   unchanged. Proves the hard gate cannot fire accidentally.
3. **Suppress+shadow, trace off:** → `fallback reason=trace_off`
   only; `[l3-shadow-token]` shows `unstamped` mismatches as in
   Phase 1. Proves stamping precondition fails safe.
4. **All three on:** expect, characteristically,
   `fallback reason=no_cp_ack` dominating the per-candidate lines
   (§11.2.1 causality — fresh tokens cannot be acked yet at drain),
   `suppressed=0` in every summary, `would_suppress≈0`, and PM4
   counters **unchanged** vs step 1 (no `NoteNativeDispatch` added,
   §11.4). Any `would-suppress` line for a fresh `(serial, ordinal)`
   is itself a bug signal (stale/colliding ack key — serials are
   monotonic per trace file, so investigate before trusting the
   registry): acks recorded by *earlier* submits' consumes under the
   same `(serial, ordinal)` must never match a later candidate.
5. **Ack-registry audit (offline join):** every `kind=1` ack is
   internal-only (not logged per-pop); validate indirectly — drain
   `no_cp_ack` fallbacks for serial S ordinals must correspond to
   `[l3-shadow-token] match` lines (6791-style classification) at the
   same `(serial, ordinal)` occurring *after* that submit's
   `[l3-suppress]` summary point. Mismatched joins falsify the
   registry keying, not just the drain.

Success criterion for **this prep** (not for excision): steps 1–4
behave as above with zero gameplay/PM4 delta attributable to Phase
2. Excision enabling (main) additionally requires: §10.5 residual
policy decided (pre-CP drain ack vs deferred submit, sampled
guest-oracle cadence), kind-2 ack required, scheduler-owned span
lifetime, EOP/recorder threading — each a separate reviewed change.

### 11.6 Risks, limits, inspection notes

- **Not built by this workstream.** Main must build; watch
  specifically: (i) `L3StampedCandidate` aggregate initialization in
  `BuilderTraceWalk::NoteDispatch` (field order:
  packet/serial/data/ordinal/ra_ok/stamped_ok); (ii) the ack-table
  mask arithmetic (`RingSlots*2 == 8192` slots — if `RingSlots`
  changes, the mask and array size must change together); (iii)
  `BuilderTrace().file` read in the drain's empty-candidate path
  (only reached after `TraceBuilderDispatches` ran `Init()` for this
  submit; no new lock — `file` is set once under `call_once` and only
  read here); (iv) new strong symbol
  `AgcDriverL3BuilderShadowAck_nid_no_patch` has no caller yet
  (expected; dead-but-defined mirrors the Phase-1 counters exports —
  if the toolchain uses `-Werror=unused-function`-style diagnostics
  for extern-C definitions, none apply to exported symbols).
- **Locking:** all new shared-state access is under the existing
  token-ring leaf mutex (ack insert inside the consume lock; lookup +
  ring re-read inside the drain lock) or relaxed atomics; logging and
  `NoteFallback` run after unlock. `L3SuppressEnabled()` inside the
  consume lock reads only cached-env bools. The drain's per-candidate
  ring scan is bounded (≤4096 slots/candidate, only when suppression
  was requested) — in a monster submit (§1: ~1500 817d candidates at
  one serial) this is the only new submit-path cost, and it is
  diagnostic-only; main may hoist it if excision lands.
- **Ack semantics risk (documented, not hidden):** kind-1 acks prove
  "popped at the 817d gate", not "matched + native recorded"
  (§11.1). Because nothing is excised yet this cannot corrupt
  execution; it *would* matter the moment excision is wired against
  kind-1 acks. Main must require kind 2 before any excision (one-line
  drain-condition change + the `renderCompute.cpp` call site).
- **Known Phase-1 limits inherited (§10.7):** FIFO order assumption,
  thin/meta early paths skipping the consume, `guest_pc=0` ring
  misses — all surface here as `unstamped`/`token_gone`/`no_cp_ack`
  fallbacks rather than wrong decisions, which is the safe direction.
- **Rollback:** unset `KYTY_L3_BUILDER_SUPPRESS` (and/or
  `KYTY_L3_BUILDER_SHADOW`) → exact Phase-1 behavior (truth table row
  1); no env, file, or state persists across runs. Code rollback is
  the two-file diff of this section; removing the (unused) ack symbol
  and drain call restores Phase-1 sources exactly, since Phase-1
  mint/stamp/consume logic is unchanged apart from the additive
  `ra_conjunction` field, the additive ack insert in consume
  (gate-checked), and `TraceBuilderDispatches`' return value.

## 12. TOKEN-DERIVE — mint authority rework: expected address demoted to telemetry

**Status:** implemented uncommitted in `EntryGpu.cpp` (L3 token regions
only) + comment-only updates in `Cb/src/Dispatch.cpp` + this section.
**No build was run by this workstream** (main builds). No GPU/game run.
`renderCompute.cpp` untouched (read-only; main wires nothing new).

**Why.** The mint/stamp/drain path compared builder-derived `data_addr`
against a baked-in expected constant (default `0xa8f5600`, run-6768
cluster; env override `KYTY_L3_BUILDER_SHADOW_DATA_ADDR`). Recent
deterministic runs cluster at `0xa957a00` (6786/6787/6791 CP-side), so
tokens were rejected at mint (queue empty 7/7 in 6791) even though the
CP-side consume already verifies the full authority triple
(`token_data == cs_regs.data_addr`, `shader_hash == 817d…`,
`token_ra == cp_ra`). The constant gate was redundant defense that breaks
on any layout/ASLR/session variance.

**Audit (pre-rework, `EntryGpu.cpp`).** Three expected-addr comparisons:
(1) mint `L3ShadowRecordToken`: `data_addr != expected → rejected_addr++`,
drop — after an RA gate (`caller_return != 0x9330eb6 → rejected_ra++`,
drop) and `data_addr==0 → unresolved++`, drop; (2) stamp
(`BuilderTraceWalk::NoteDispatch`): stamp only if trace `guest_pc == RA`
**and** walk `data_addr == expected`; (3) drain (`L3SuppressDrainDecide`):
`token.data_addr == expected && candidate.data_addr == expected`, else
`data_addr` fallback. Note the builder side had already moved to
record-all (`79b50c4`: `Dispatch.cpp` mints every 1×1×1 with its in-frame
RA), so the Entry-side RA mint gate re-imposed builder gating the builder
had removed.

**Change — authority split.**
- *mint = record-all:* every 1×1×1 stub30 dispatch forwarded by the
  builder is ring-recorded with RA + derived `data_addr` **as-is**. No
  expected-addr rejection, no RA rejection. Mismatches vs expected are
  counted as telemetry only: `addr_vs_expected_mismatch` /
  `ra_vs_expected_mismatch` (old `rejected_addr`/`rejected_ra` log keys
  kept as aliases of the same values; the CP-side counters API's third
  out-param keeps its slot and now carries the mismatch count). Sole
  remaining mint filter: derived `data_addr==0` (no COMPUTE_PGM LO/HI
  pair derived — value-independent pre-filter, `unresolved`).
- *stamp = bind to submit:* stamp gate drops the addr conjunct (trace
  `guest_pc == RA` conjunction retained and recorded); the trace-walk
  `data_addr` is recorded as-is into new token field `stamped_data_addr`.
- *CP consume = verify:* unchanged authority (above), read-only here.
- *drain = telemetry (log-only, `suppressed=0` always):* data check is now
  self-consistency `token.data_addr == candidate.data_addr` (mint-derived
  vs trace-walk, same stamped packet) instead of `== expected`. ENC-FIX
  hard gates preserved byte-for-byte in logic: ack `kind>=2`, ack identity
  (`builder_seq`/`data_addr` vs token), RA conjunction, fallback buckets,
  `[l3-token-counters]` emission. Suppression remains impossible.
- `KYTY_L3_BUILDER_SHADOW_DATA_ADDR` now steers **only** the telemetry
  baseline (default `0xa8f5600`); it can no longer affect minting.

**Ring-pressure analysis (record-all vs 4096 ring).** Run-6768
builder-trace (§1): 28,982 direct dispatches; dominant-RA rows 14,839, of
which the 817d cluster is 1,471 (the same RA's top other cluster alone is
5,096 rows). Record-all therefore hands the ring every 1×1×1 dispatch
(trace carries no dims, so the exact 1×1×1 fraction is unquantified
in-tree; upper bound = all direct rows), while CP pops one token per
817d-hash dispatch. Expected consequences, all bounded and counted:
queue depth grows while non-817d 1×1×1 tokens accumulate; at 4096 queued
tokens further mints drop (`dropped++`, try_lock — guest threads never
block, memory fixed); CP FIFO pops may land on non-817d tokens and
classify `data_addr`/`builder_ra` mismatches (drift is visible in
CP logs, §10.7 limits apply). No addr-based pre-filter was reintroduced;
the existing non-addr filters (builder 1×1×1 gate, derived-nonzero,
trace-RA stamp conjunction for drain candidates) are the cheap pre-filters
that already exist. If drift dominates the next run's CP classify counts,
the fix is CP-side selective pop (main's file), not mint filtering.

**Validation recipe (next run, main).** Phase-1 envs (§10.6, no
`KYTY_L3_BUILDER_SHADOW_DATA_ADDR` override required):
`KYTY_L3_BUILDER_SHADOW=1 KYTY_BUILDER_TRACE=1
KYTY_COMPUTE_DISPATCH_ORIGINS=1`. Expect: `[l3-token-counters]` with
`minted>0` (independent of the live cluster address), `stamped>0`,
`queue_depth>0` at times, `addr_vs_expected_mismatch` tracking
minted-minus-cluster matches (nonzero is now *expected* telemetry, not a
failure), `suppressed=0`; CP-side `[l3-shadow-token]` pops occurring
(consumed>0; `match`/`MISMATCH` classify per the authority triple —
mismatch reasons are the diagnostic, empty-queue should no longer be
7/7). Rollback: this diff only; unset shadow env → pre-existing off path.

