# FRIDA-VALIDATE: runtime contract validation of the descriptor packer

Workstream: FRIDA-VALIDATE
Status: implementation complete, self-tested; **not yet run in the game**
Scope: `tools/frida/` (probe + runner) and this document only.
No emulator build, no GPU/game run was performed as part of this work.

---

## 1. Purpose

`0x175FE50` is a descriptor packer in the guest engine (called by the 817d
host, the fb3c host, the grandparent pass and the old-fb3c translator). The
L4 work redirects this function to a native C++ implementation
(`core/relinker/l4/`, `KytyL4DescriptorPacker`). This workstream adds an
**independent runtime validator**:

- it hooks the real function entry with frida-gum's Interceptor,
- captures the arguments and the 16-byte output on every call,
- re-implements the documented contract in a **separate C reference
  implementation** (no shared code with the L3 shadow path or with L4),
- compares the observed result with the reference and reports
  PASS / FAIL per call plus aggregate counters.

Because the hook sits on the *entry* of `0x175FE50`, the same probe validates
the guest implementation when the L4 redirect is off and the native L4
implementation when the redirect is on: either way the 16 bytes left in the
output buffer are produced by whichever implementation is installed, and both
are compared against the same independent reference.

The probe never modifies registers, arguments or memory; it only reads.

---

## 2. Files

| File | Purpose |
|---|---|
| `tools/frida/contract_probe.c` | the probe (executable + shared library build) |
| `tools/frida/run_probe.sh` | builds both artifacts, runs the self tests, prints the in-game template |
| `docs/dev/experimental/FRIDA_CONTRACT.md` | this document |

All C code carries the `// FRIDA-VALIDATE` marker.

---

## 3. Contract being validated

The authoritative source is the Ghidra decompile
`findings/GHIDRA/decompiled/0175fe50_descriptor_packer.c` plus
`docs/dev/experimental/L4_PROTOTYPE.md` section 2.1. Calling convention
(SysV x86-64): `RDI` = output pointer (16 bytes, written only on success),
`RSI` = input descriptor, `RAX` = return code.

### 3.1 Input descriptor layout

The descriptor is an **overlapped** structure (`RSI`):

| Offset | Size | Field | Use |
|---|---|---|---|
| `+0x00` | qword | base | packed into words 0/1; alignment check |
| `+0x08` | qword | field1 | low dword packed into word 2 |
| `+0x0C` | dword | **type** | high dword of `+0x08`; must be `<= 0x4D` |
| `+0x10` | dword | field2 | low 12 bits into word 3; second range-check argument |
| `+0x14` | dword | **stride** | high dword of `+0x10`; packed into word 1 |
| `+0x18` | qword | size | minimum-size and base-alignment checks |
| `+0x20` | qword | field4 | low 2 bits into word 3 |
| `+0x24` | byte | flags | bit 0 tag bits, bit 1 skip null-base, bit 2 relax stride |

> Note: an early task summary listed "base +0x18, size +0x20". The decompile
> and the L4 contract proof put **base at `+0x00`, size at `+0x18`, field4 at
> `+0x20`**. The probe follows the decompile.

### 3.2 Type table

- qword array at VA `0xA2C51A0`, indexed by type (low 32 bits used),
- 10-byte entries at VA `0xA2C5760`, index = `raw & 0x3F`,
- `derived = entry[3] << (entry[0] & 0x1F)` when `raw < 0x3D`, else `0`.

The probe snapshots both tables at attach time (they are static) and degrades
gracefully if they are unreadable: type/stride/size validation is then
skipped, only the `type > 0x4D` error can be checked.

### 3.3 Validation order and packing

1. `type > 0x4D` -> `0x8A6C0010`.
2. `raw < 0x3D`: `gate = min(4, derived)`; `size < gate` -> `0x8A6C0002`.
3. Stride checks -> `0x8A6C002E`:
   `((gate-1) & stride) != 0`, or `stride != 0 && !(flags & 4) && stride < derived`,
   or `stride == 0 && (int32)field4 == 0 && derived != (uint32)field1`.
4. Base checks: `!(flags & 2) && base == 0` -> `0x8A6C000A`;
   otherwise if alignment applies, `((size-1) & base) != 0` -> `0x8A6C0002`.
5. Range check via `0x1764420` (not modelled - see below).
6. On success write 16 bytes:

```
word0 = (u32) base
word1 = (u16)(base >> 32) | ((stride & 0x3fff) << 16)
word2 = (u32) field1
word3 = (type << 12) | (field2 & 0xfff) | ((field4 & 3) << 28)
if (flags & 1) { word1 |= 0x80000000; word3 |= 0x00E00000; }
```

The helper `0x1764420(size-1 or size, (int)field2)` is outside this contract.
The reference assumes it succeeds. A guest non-zero return after all contract
checks passed is reported as `CALLEE_REJECT` (evidence for a post-validation
reject, e.g. a range check), **not** as a contract mismatch.

---

## 4. Tool design

### 4.1 Modes

`contract_probe` (executable):

- `--selftest`: hooks a local toy function with the same signature and checks
  the capture/compare/aggregate logic (see section 6).
- `--target <hex>` / `--va <hex> --bias <hex>`: hooks an address in the
  current process, runs for `--seconds N`, prints the summary.

`libcontract_probe.so` (built with `-DCONTRACT_PROBE_LIB`): a constructor
reads the environment, snapshots the type table and attaches; a destructor
prints the summary. This is the in-game mode (`LD_PRELOAD`).

### 4.2 Capture

`on_enter` saves into per-invocation listener data (recursion-safe):
call number, `RDI`/`RSI`/`RAX`, a 0x28-byte descriptor snapshot and the
16-byte output snapshot. `on_leave` reads the return value (`RAX`), the
16-byte output after the call, classifies it and aggregates.

`RDI`/`RSI` come from `gum_invocation_context_get_nth_argument()`; `RAX`
comes from the saved `cpu_context`. `RAX` is captured as `rax_in` on entry
(the decompile shows no `RAX` input use) and as `ret` on exit.

### 4.3 Verdicts

| Verdict | Meaning |
|---|---|
| `PASS` | reference and guest agree (error code, or identical 16 bytes) |
| `FAIL_OUTPUT` | both succeeded but the 16 bytes differ (exact hexdiff logged) |
| `FAIL_ERROR` | both failed with different error codes |
| `FAIL_GUEST_OK_REF_ERROR` | reference rejects, guest reports success |
| `FAIL_WRITE_ON_ERROR` | guest returned an error but changed the output buffer |
| `CALLEE_REJECT` | contract passed, guest returned non-zero (range check) |
| `SKIP_UNREADABLE` | descriptor or output not readable - skipped safely |
| `SKIP_TYPE_TABLE` | type table unavailable - output comparison skipped |

Per call the log line contains call number, tid, depth, pid, input registers,
all descriptor fields, return code, output before/after, the reference
prediction and the verdict. Throttling: first 32 calls, then every 64th
(`--throttle first:every`, `all`, `none`); failing calls are always logged up
to 256 lines. The summary aggregates verdicts, return-code histogram and
output-write counters.

### 4.4 Safety

- Reads use `gum_memory_read_into()`: on Linux it uses `process_vm_readv`
  and stops at the first unreadable page, so a bogus pointer can never fault
  the game. Null pointers are never dereferenced.
- No register, argument or memory writes anywhere.
- Attach is refused unless the target is mapped **executable**.
- Optional prologue fingerprint (`--fingerprint` / env) refuses to hook if the
  first bytes do not match, protecting against a wrong-but-mapped address.
- In `LD_PRELOAD` mode the hook is installed in the constructor, before any
  guest thread runs, so the prologue patch cannot race with execution.
- No detach in the destructor (threads may still be running at process exit);
  the executable detaches explicitly.

---

## 5. Build and run

The private frida-gum build at
`/mnt/hdd/anykyty-re/oss/frida-gum-build` provides `libfrida-gum-1.0.so`
(wxWindows 3.1 licence: linking is allowed, this tool is a private/dev build
and is not shipped).

Exact commands (also wrapped by `tools/frida/run_probe.sh`):

```sh
GUM_BUILD=/mnt/hdd/anykyty-re/oss/frida-gum-build
export PKG_CONFIG_PATH=$GUM_BUILD/meson-uninstalled:$GUM_BUILD/meson-private
OUT=/tmp/opencode/frida-contract-probe
mkdir -p "$OUT"

# executable
gcc -O2 -g -Wall -Wextra $(pkg-config --cflags frida-gum-1.0) \
  tools/frida/contract_probe.c -o "$OUT/contract_probe" \
  $(pkg-config --libs frida-gum-1.0) -Wl,-rpath,$GUM_BUILD/gum

# LD_PRELOAD shared library
gcc -O2 -g -Wall -Wextra -fPIC -shared -DCONTRACT_PROBE_LIB \
  $(pkg-config --cflags frida-gum-1.0) \
  tools/frida/contract_probe.c -o "$OUT/libcontract_probe.so" \
  $(pkg-config --libs frida-gum-1.0) -Wl,-rpath,$GUM_BUILD/gum
```

The build dir currently ships only the shared library. To link a static
`libfrida-gum-1.0.a` instead, reconfigure the private build with
`-Ddefault_library=static` and link the archive plus its private deps
(`capstone`, `glib`, `libunwind`, ...); nothing in the probe source changes.

Runner:

```sh
tools/frida/run_probe.sh                # build + selftest + LD_PRELOAD smoke
tools/frida/run_probe.sh --build-only
tools/frida/run_probe.sh --selftest-only
```

`GUM_BUILD`, `OUTDIR` and `CC` are overridable.

### 5.1 In-game run (main decides when)

Determine the load bias: `0` for a non-PIE image (the L4 default assumes
`0x175FE50` is the runtime VA), or the first mapping start of the executable
from `/proc/<pid>/maps` (or gdb `info proc mappings`) for a PIE image. Data
addresses get the same bias.

```sh
OUT=/tmp/opencode/frida-contract-probe
LD_PRELOAD=$OUT/libcontract_probe.so \
KYTY_CONTRACT_PROBE_BIAS=0 \
KYTY_CONTRACT_PROBE_FINGERPRINT=55:48 \
KYTY_CONTRACT_PROBE_OUT=$OUT/game.log \
  <game command line>
```

Environment variables:

| Variable | Default | Meaning |
|---|---|---|
| `KYTY_CONTRACT_PROBE_VA` | `0x175FE50` | guest VA of the packer |
| `KYTY_CONTRACT_PROBE_BIAS` | `0` | load bias added to VAs |
| `KYTY_CONTRACT_PROBE_TARGET` | `VA+bias` | absolute target address override |
| `KYTY_CONTRACT_PROBE_TYPE_INDEX` | `0xA2C51A0+bias` | type index table |
| `KYTY_CONTRACT_PROBE_TYPE_ENTRIES` | `0xA2C5760+bias` | 10-byte type entries |
| `KYTY_CONTRACT_PROBE_FINGERPRINT` | none | hex pairs, e.g. `55:48` |
| `KYTY_CONTRACT_PROBE_THROTTLE` | `32:64` | `first:every`, `all`, `none` |
| `KYTY_CONTRACT_PROBE_OUT` | `stderr` | log path, `stderr` or `stdout` |
| `KYTY_CONTRACT_PROBE_OFF` | unset | `1` = load the .so but do not hook |

The fingerprint must be taken from the actual image (`objdump -d` at the
target VA); `55:48` is an example (`push rbp; ...`), not a guarantee.

---

## 6. Self-test plan and result

`contract_probe --selftest` attaches to a local toy function
`toy_packer(out, desc)` with the same signature, a synthetic type table, and
13 cases. Each case is checked against the expected verdict:

| Case | Expected |
|---|---|
| valid_basic | PASS |
| valid_flag1_tags | PASS |
| valid_flags2_base0 | PASS |
| corrupt_output (toy writes a wrong byte) | FAIL_OUTPUT |
| type_error_agrees | PASS |
| type_error_guest_ok | FAIL_GUEST_OK_REF_ERROR |
| stride_error_agrees | PASS |
| stride_error_guest_other | FAIL_ERROR |
| null_base_agrees | PASS |
| callee_reject | CALLEE_REJECT |
| unreadable_desc (pointer 0x1) | SKIP_UNREADABLE |
| unreadable_out (pointer 0x1) | SKIP_UNREADABLE |
| write_on_error | FAIL_WRITE_ON_ERROR |

Observed:

```
SELFTEST PASS (13 cases, 0 failures)
```

`run_probe.sh` additionally LD_PRELOADs the `.so` into a small non-PIE
fixture and checks the exact in-game path (constructor attach, capture,
comparison, destructor summary): one correct call -> `PASS`, one corrupted
call -> `FAIL_OUTPUT`:

```
== preload smoke OK (1 PASS + 1 detected FAIL_OUTPUT)
```

Attaching to an unmapped address is also refused cleanly (verified with
`--target 0x1` and by preloading into `/bin/true` with the default target):
the process continues and exits normally.

---

## 7. How this validates the L4 native function at runtime

The probe and the L4 implementation are independent:

- different code bases (C probe vs. C++ `core/relinker/l4`), no shared
  headers or functions;
- the reference was written from the documented contract, not copied from
  the L4 source;
- the probe observes the real function through the Interceptor, it does not
  call the L4 entry.

With the L4 redirect **on**, every call to `0x175FE50` enters the hook first
and then continues into `KytyL4DescriptorPacker`; the 16 bytes compared are
the native implementation's output. With the redirect **off**, the same
comparison runs against the guest implementation. Agreement of both with the
same reference is runtime, in-game, independent evidence for the native L4
implementation, and a `FAIL_*` verdict localizes an exact byte or error-code
difference. `CALLEE_REJECT` calls are reported separately so the unmodelled
range check does not pollute the pass/fail statistics.

---

## 8. Risks and limits

- **Wrong-but-mapped address**: mitigated by the executable-mapping check and
  the optional fingerprint, but a correct fingerprint is the user's
  responsibility.
- **Overhead**: the hook runs on every call (full context save + C callback +
  two guarded reads). The packer is hot; throttling only limits logging. Use
  `KYTY_CONTRACT_PROBE_OFF=1` to disable, and expect a measurable slowdown
  while attached.
- **Prologue rewriting by the game**: the probe assumes the target bytes are
  stable after the constructor. Relink-time L4 patching happens before the
  process starts, so this is expected to hold; runtime self-modifying guest
  code would be a problem.
- **Range check not modelled**: `0x1764420` is deliberately out of scope;
  those calls are classified `CALLEE_REJECT`, not validated.
- **Type table drift**: the table is snapshotted at attach; if the game
  initializes it later, the probe skips output comparison
  (`SKIP_TYPE_TABLE`). Point the env vars at the live table if needed.
- **Destructor summary**: if the game crashes or is killed, no summary is
  printed; the log lines up to that point remain.
- **Thread interleaving**: counters and logging are mutex-protected, but the
  summary at process exit may miss in-flight calls.

---

## 9. Explicit non-goals

No emulator build, no GPU run, no game run. The probe was built and tested
only against the private gum build and local fixtures. Running it in the game
is left to the main session.
