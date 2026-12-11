# L4-BOOT / L4-BOOT2 — relink-time redirection of one small engine function

**Status:** experimental prototype, design + standalone-tested code, wired
into the relinker behind the env gate. No emulator build, no GPU run, no game
run in this workstream.
**Branch:** `experimental/engine-native-backend` (HEAD `2d0da91ada`)
**Markers:** `// L4-BOOT` for the original prototype, `// L4-BOOT2` for the
review fixes (real pipeline data, atomic apply, guest-ABI entry, packer and
overlap fixes).
**Env gate:** `KYTY_L4_REDIRECT`, default unset = fully OFF.

L4-BOOT2 changes `core/relinker/relinker/src/pipeline/RelinkerPipeline.cpp`
(the hook region) and `core/relinker/CMakeLists.txt`; everything else here is
under `core/relinker/l4/`.

This document records the relinker map, the chosen function and its
contract, the prototype, the dry-run evidence, the validation plan, the
metrics and the risks. It follows §22 of `docs/dev/NATIVE_BACKEND_PLAN.md`
(version-aware static identification, relink-time redirection, generated
ABI-compatible entry points, env-gated and reversible).

---

## 1. Relinker map: where a NID becomes an implementation

There are two binding layers. L4 has to know both, because one is the
mechanism for library imports and the other is the mechanism for engine
functions inside the executable.

Line numbers are for HEAD `2d0da91ada`. The L4-BOOT2 hook in §3.3 sits
between the unused-NID/PLT-compaction block and `BuildDynamicSection`
(originally `RelinkerPipeline.cpp:639-686`), so later line numbers in that
one file are shifted.

### 1.1 Host modules: `nid_patcher` renames exports/imports to NIDs

The host reimplementation libraries are ordinary shared objects whose
exported names are readable C++ names. A post-build step rewrites
`.dynsym`/`.dynstr` so the same symbols carry the PS5 NID names.

| Step | Location |
|---|---|
| CLI driver, reads/writes the file, calls the patcher | `core/libs/nid/src/main.cpp:61-125` |
| `ElfNidPatcher::PatchNids` (ELF64 rewrite) | `core/libs/nid/src/ElfNidPatcher.cpp:371-677` |
| Export map and import map are built here | `core/libs/nid/src/ElfNidPatcher.cpp:505-506` |
| Per-symbol name selection (export → NID, undefined import → NID) | `core/libs/nid/src/ElfNidPatcher.cpp:516-546` |
| Symbol name written back into `.dynsym` | `core/libs/nid/src/ElfNidPatcher.cpp:661` |
| `gnu.hash`/`hash` rebuild after reordering | `core/libs/nid/src/ElfNidPatcher.cpp:669-676` |
| Import resolution / `_nid_no_patch` / `_nid_postfix` handling | `core/libs/nid/src/NidResolver.cpp:31-89` |
| NID = SHA1(name + PS5 suffix), base64 | `core/libs/nid/src/NidCompute.cpp:16` |
| `Patching NIDs for libc` / `Patching NIDs for ${LIB_NAME}` | `core/libs/CMakeLists.txt:187-200`, `:257-263` |

So the "NID → implementation" binding for a library function is simply the
`.dynsym` entry of the host `.prx`: the NID string is the symbol name and
`st_value` is the implementation address. The guest import with the same NID
is resolved by the dynamic loader at load time
(`core/libs/prx/libkernel/Module/src/DynamicLoader.cpp:467-502` `dlopen`,
`:535-574` `dlsym`).

**Redirection hook at this layer:** rename the guest import's NID to a new
alias that only the host module exports. That is exactly the `rename` that
the relinker already performs, so no runtime recognition is needed.

### 1.2 The relinker: guest executable imports → host libraries or guest modules

| Step | Location |
|---|---|
| `relinker` target | `core/relinker/CMakeLists.txt:255-265` |
| Import extraction from `RELA`/`JMPREL` into `NidReference` | `core/relinker/relinker/src/pipeline/RelinkerPipeline.cpp:416-481` (`push_back` at `:476`) |
| Replaced-PLT-stub analysis | `core/relinker/relinker/src/analysis/ReplacedPltStubs.cpp:41` |
| Syscall trap rewriting (the other `RelinkPatch` producer) | `core/relinker/relinker/src/pipeline/RelinkerPipeline.cpp:520-541` |
| Dynamic section rebuilt from the surviving imports | `core/relinker/relinker/src/pipeline/RelinkerPipeline.cpp:609-665`; `core/relinker/relinker/src/output/SysVDynamicSectionBuilder.cpp:66-169` |
| Guest-module import/export binding, `#moduleN` aliases, `BindingAliases` | `core/relinker/relinker/src/guest/GuestModuleBuilder.cpp:71-84`, `:140-166`, `:215-228`, `:245-283`, `:285-331`, `:375-386` |
| Final platform patcher (PLT/GOT emission, extra block) | `core/relinker/relinker/src/pipeline/Conversion.cpp:160-187`; `core/relinker/elfpatcher/src/linux/LinuxElfPatcher.cpp:431+` |
| Trampoline append + entry patch (existing mechanism) | `core/relinker/elfpatcher/src/linux/LinuxElfPatcher.cpp:390-430`, `:779-780`; `Codegen::TrampolineSite` in `core/relinker/codegen/include/codegen/CodegenTypes.hpp:32-43` |
| Stub relocation fixups (only in-image targets) | `core/relinker/codegen/src/x86/StubBodyBuilder.cpp:112` (`ApplyStubRelocations`) |
| Game patch application (`va`/`expected`/`value`) and overlap checks | `core/relinker/relinker/src/pipeline/Conversion.cpp:64-74`, `:114-118`, `:131-142` |
| Patch file parser | `core/relinker/relinker/src/patching/GamePatch.cpp` |

`NidReference` is `core/relinker/domain/include/domain/Types.hpp:64-74`:
`Nid`, `Library`, relocation type, relocation table offset, GOT address,
addend, weak/function/type. `RelinkPatch` is
`core/relinker/relinker/include/relinker/domain/RelinkResult.hpp:9-12`
(file offset + bytes), applied by `Conversion.cpp:114-118`.

**Redirection hook at this layer:** an L4 pass that (a) renames one
`NidReference` to the native alias in both `nidRefs` and `dynamicRefs`,
(b) appends one `RelinkPatch` that rewrites the target function's entry to an
indirect jump through that import's GOT slot, and (c) keeps the repurposed
GOT slot in `.rela.plt` when the unused-NID filter removed it. Both are
existing data structures; nothing new is needed in the loader.

### 1.3 Why not the existing trampoline path for the native call

`TrampolineSite` bodies are appended inside the executable image and their
`StubRelocation`s are resolved against `siteAddress + SiteTarget`
(`StubBodyBuilder.cpp:112`). They cannot name a host-module address. They
are the right mechanism for instruction lowering, but a native C++
implementation lives in a host `.prx`, so L4 needs a GOT import as the
cross-image edge. That is why the prototype redirects through a
`JUMP_SLOT` GOT entry instead of extending the trampoline machinery.

---

## 2. Chosen function and contract proof

Two entries are in the prototype table. `descriptor_packer` is the real ABI
target; `default_noop_callback` is the pipeline smoke target and exposes a
constraint worth recording.

### 2.1 Primary: descriptor packer `0x175FE50`

Sources: DB `functions.id=110`, `contracts.function_id=110`
(`/mnt/hdd/anykyty-re/db/re.sqlite`), Ghidra
`findings/GHIDRA/decompiled/0175fe50_descriptor_packer.c` (424 bytes,
status OK), `findings/GHIDRA/INDEX.md:24,75-77`.

**Calling convention (SysV x86-64), proven from the decompile:**

| Item | Value |
|---|---|
| Entry | VA `0x175FE50`, 424 bytes |
| Arg 1 | `RDI` = output pointer, 16-byte packed descriptor written **only on success** |
| Arg 2 | `RSI` = input descriptor struct |
| Return | `RAX` = 0 on success, otherwise an error code |
| Stack args | none |
| Callee-saved registers | preserved (compiled guest code) |
| Caller-saved | standard SysV |
| Stack canary | global at `_DAT_0a3e9fa8` (VA `0xE3E9FA8`), checked through `0x9368A00` on every exit |
| Threading / sync | none; runs in the caller's thread |
| TLS | none |

**Input descriptor fields (`RSI`):**

| Offset | Field | Use |
|---|---|---|
| `+0x00` | base (qword) | packed into words 0/1, alignment checked |
| `+0x08` | field1 (qword) | packed into word 2; low dword used in a stride check |
| `+0x0C` | type (word) | must be <= `0x4D`; selects the type table entry |
| `+0x10` | field2 (dword) | packed into word 3; passed to the range check |
| `+0x14` | stride (dword) | packed into word 1; alignment/size checks |
| `+0x18` | size (qword) | minimum-size and base-alignment checks |
| `+0x20` | field4 (qword) | low 2 bits packed into word 3 |
| `+0x24` | flags (byte) | bit 0 sets tag bits, bit 1 skips the null-base rejection, bit 2 relaxes the stride check |

Note `+0x0C` and `+0x14`/`+0x24` overlap qword views of the struct: type is
the high dword of the qword at `+0x08`, stride is the high dword of the qword
at `+0x10`, flags is byte 4 of the qword at `+0x20`. The native ABI entry
must reproduce that layout.

**Type table:** qword array at VA `0xA2C51A0` indexed by type; the low 32
bits `raw` are used. If `raw < 0x3D`, `index = raw & 0x3F` and a 10-byte
entry at `0xA2C5760` gives `derived = entry[3] << (entry[0] & 31)`. Otherwise
`derived = 0`.

**Return codes:** `0x8A6C0010` type > `0x4D`; `0x8A6C0002` alignment/size;
`0x8A6C000A` null base when flag bit 1 is clear; `0x8A6C002E` stride checks;
otherwise the (int) result of the callee at `0x1764420`.

**Side effects:** validates, calls `0x1764420(size-1, (int)field2)`, and on
success writes 16 bytes at `RDI`:

```
word0 = (u32)base
word1 = ((u16)(base >> 32)) | ((stride & 0x3fff) << 16)
word2 = (u32)field1
word3 = (type << 12) | (field2 & 0xfff) | ((field4 & 3) << 28)
if (flags & 1) { word1 |= 0x80000000; word3 |= 0x00e00000; }
```

**Output contract:** exactly those 16 bytes, nothing written on failure.
The four callers are the 817d host (`0x2F90380`), fb3c host (`0x2C6E940`),
grandparent (`0x93515B0`) and old-fb3c (`0x93573A0`) descriptor loops, so the
function is not title-specific.

### 2.2 Smoke: default noop callback `0x4012D0`

DB `functions.id=131`, `contracts.function_id=131`. One byte: `C3`.
It ignores `RDI`, returns nothing, has no side effects, and is installed
into cell `0xE4E75E0` by `0x45EB3F0` (`lea rax, [0x4012D0]` at `0x45EB425`,
store at `0x45EB42C`).

**Important constraint:** a 1-byte function cannot be entry-patched (an x86-64
indirect jump needs 6 bytes). `default_noop_callback` is therefore a
cell-value patch target, not an entry-patch target; the prototype table marks
it `NeedsImportSlot=false` and the planner refuses it with a diagnostic. It
still proves selection, counters and the native callback, and it shows that
the L4 planner must check the target size before promising a redirect.

---

## 3. Prototype

### 3.1 Files

All L4 sources live under `core/relinker/l4/`; L4-BOOT2 also edits the
relinker hook region and its CMake file.

| File | Purpose |
|---|---|
| `include/l4/Redirect.hpp` | redirect table, env selection, plan types, counters |
| `src/Redirect.cpp` | selection, x86-64 patch encoding, planner, atomic counters |
| `include/l4/NativeDescriptorPacker.hpp` | native contract types for `0x175FE50` |
| `src/NativeDescriptorPacker.cpp` | native implementation of the packing contract + noop callback |
| `include/l4/GuestAbi.hpp` | guest-ABI entry declaration, installed dependencies, sentinel |
| `src/GuestAbi.cpp` | `extern "C"` guest-ABI entry reading the overlapped descriptor |
| `tests/L4StandaloneTests.cpp` | standalone asserts and the dry-run printer |

`core/relinker/relinker/src/pipeline/RelinkerPipeline.cpp` owns the hook
region and `core/relinker/CMakeLists.txt` registers the L4 sources and the
standalone test. The hook translation unit passes a
`-fsyntax-only -Wall -Wextra` check and the L4 test TU compiles and runs with
the system compiler (no emulator build was run).

### 3.2 Selection and planning

`KYTY_L4_REDIRECT` accepts `off`/`0`/unset (no redirects), `all`, or a
comma/space separated list of table names. `name@<nid>` additionally names
the existing import slot to repurpose. Unknown names throw
(`std::invalid_argument`), never silently succeed.

`PlanRedirects(requests, imports, functions, availableLibraries)` is pure
and returns:

* `Renames`: `{import index, old NID, new native symbol, native library}`;
* `Patches`: `{function VA, target VA, bytes, description, import index}`
  where bytes are `FF 25 disp32` (`jmp qword ptr [rip+disp32]`) to the GOT
  slot and the import index pairs the patch with its rename;
* `Diagnostics`: one line per refused entry;
* `Counts`: planned `StaticallyRedirectedCalls`,
  `GuestMemoryDependenciesRemoved` (the pipeline counts applied patches).

It refuses an entry when: no function range was derived from
`.eh_frame`/dynsym, the target is shorter than 6 bytes, the entry has no
import slot, every slot with the import NID is not unused, the import NID is
missing, the native library is not in the needed set (matched by module stem,
case-insensitively), the entry-byte fingerprint does not match, the same
import was already used by another redirect, or the rel32 displacement is out
of range. Every refusal is a diagnostic and leaves the image unchanged (fail
closed). `ImportSlot::Unused` is supplied by the pipeline from the surviving
reference list, never hard-coded.

The fingerprint fields (`FunctionRange::EntryBytes` vs `ExpectedPrefix`) are
the version-aware gate required by §22: an entry is only applied when the
first bytes of the function match the recorded pattern. The table ships
with an empty fingerprint because dump bytes must not enter the repo
(standing rule); production fills it from the private DB build identity.

### 3.3 Relinker integration (applied, env-gated, not built here)

CMake (`core/relinker/CMakeLists.txt`): `Redirect.cpp` and
`NativeDescriptorPacker.cpp` are in `relinker_core`, `l4/include` is a public
include directory, and `l4_standalone_tests` compiles the test TU together
with `Redirect.cpp`, `NativeDescriptorPacker.cpp` and `GuestAbi.cpp`.

```cmake
add_library(relinker_core STATIC
    ...
    ${CMAKE_CURRENT_SOURCE_DIR}/l4/src/Redirect.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/l4/src/NativeDescriptorPacker.cpp)
target_include_directories(relinker_core PUBLIC ... ${CMAKE_CURRENT_SOURCE_DIR}/l4/include)

add_test_executable(l4_standalone_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/l4/tests/L4StandaloneTests.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/l4/src/Redirect.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/l4/src/NativeDescriptorPacker.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/l4/src/GuestAbi.cpp)
```

The hook is no longer after `extractRela`. It runs after the unused-NID filter
and `CompactPlt`, and before `BuildDynamicSection`, so it sees the final
`nidRefs`/`dynamicRefs`, the real `Unused` answer, the `.eh_frame` function
ranges, the dynsym export sizes and the already-produced PLT/syscall patches.
The region:

* builds `ImportSlot`s from `originalNidRefs` with
  `Unused = no surviving nidRefs reference targets the GOT slot`;
* derives each target's size from `.eh_frame` (exact FDE start) or, failing
  that, an exact dynsym `STT_FUNC` export size; entry bytes are read from the
  executable segment. `RedirectEntry::GuestSize` is never the patch bound;
* passes `RedirectEntry::ExpectedPrefix` as the version fingerprint (empty in
  this build because dump bytes must not enter the repo);
* maps a patch into its executable segment and checks the full byte range
  (not just the start);
* checks the patch unconditionally against every PLT-compaction patch, every
  syscall patch and every earlier L4 patch. Game patches are still checked by
  `GamePatch::CheckOverlaps` over `result.Patches` (`Conversion.cpp:131`);
* applies the rename and the patch together or neither. A refused patch does
  not rename. On success it updates both `nidRefs` and `dynamicRefs`
  (`Nid = NewSymbol`, `Library =` the canonical needed-library spelling);
* when the filter removed the repurposed slot, re-adds it at the end of the
  `.rela.plt` table (and increments the slot count) so the loader still fills
  the GOT slot the entry jump targets;
* adds only applied patches to the counters.

`GamePatch::CheckOverlaps` already receives `result.Patches`
(`Conversion.cpp:131`), so the entry patch is checked against Intel
trampolines and game patches.

### 3.4 Native implementation

`NativeDescriptorPacker` mirrors §2.1 with the type table and range check as
explicit dependencies:

```cpp
std::uint64_t NativeDescriptorPacker(
    const DescriptorFields& descriptor,
    PackedDescriptor& output,
    const DescriptorTypeTable& types,
    DescriptorRangeCheck rangeCheck);
```

`RawDescriptorTypeTable` reproduces the decompiled table arithmetic over
injected bytes. `NativeDescriptorRangeCheck` is the native stand-in for the
guest mapping check at `0x1764420`: native host pointers do not need a guest
VA mapping probe, so it accepts. That is a deliberate semantic difference
and the main correctness risk (§7). `NativeDefaultNoopCallback` ignores its
argument and counts one native execution.

### 3.5 Guest-ABI entry and runtime wiring

`src/GuestAbi.cpp` implements the real ABI mirror:

```cpp
extern "C" std::uint64_t KytyL4DescriptorPacker(std::uint64_t output, std::uint64_t descriptor);
```

On SysV x86-64 this is RDI = 16-byte output, RSI = input descriptor, RAX =
return code. It reads the overlapped layout (`+0x0C` type, `+0x14` stride,
`+0x24` flags), calls `NativeDescriptorPacker`, and writes the 16 output bytes
only on success. A Windows x64 host build would need a register trampoline
(RCX/RDX -> RDI/RSI) because its C ABI differs from the guest's.

Dependencies are installed with
`InstallGuestAbiDependencies({typeTable, rangeCheck, memoryOps})`. Without a
type table the entry fails closed with `DescriptorErrorUnavailable`
(`0x8A6C0001`, an L4 sentinel the guest function never returns).

Wiring step (outside L4 ownership, therefore **not applied here**):

1. Add `core/relinker/l4/src/GuestAbi.cpp`,
   `core/relinker/l4/src/NativeDescriptorPacker.cpp` and
   `core/relinker/l4/src/Redirect.cpp` (the entry calls the packer and the
   counters) to the `libSceAgcDriver` sources, and
   `core/relinker/l4/include` to its include directories, in
   `core/libs/prx/libSceAgcDriver/CMakeLists.txt`.
2. At shim initialization, install the type table (a `RawDescriptorTypeTable`
   over the snapshotted bytes of `0xA2C51A0`/`0xA2C5760` from the private DB),
   a range check backed by `GuestMemory::Accessible`, and adapters for
   `GuestMemory::Read`/`Write` (`Write` has a third default argument, so it
   needs a two-argument wrapper).
3. No explicit export alias is needed: the plain `extern "C"` export is
   NID-patched to `SHA1("KytyL4DescriptorPacker" + suffix)`, and the renamed
   import computes the same NID (`Nid::ComputeNid` ignores the library name).

---

## 4. Dry-run evidence

The standalone test compiles with the system compiler only (no emulator
build) and exercises the real L4 sources:

```
g++ -std=c++20 -Wall -Wextra -Werror -Icore/relinker/l4/include \
    core/relinker/l4/src/Redirect.cpp \
    core/relinker/l4/src/NativeDescriptorPacker.cpp \
    core/relinker/l4/src/GuestAbi.cpp \
    core/relinker/l4/tests/L4StandaloneTests.cpp -o /tmp/opencode/l4/l4_tests
```

Output (L4-BOOT2):

```
dry-run (synthetic fixture, KYTY_L4_REDIRECT=descriptor_packer@synthetic_unused_nid)
  rename import[0]: synthetic_unused_nid -> KytyL4DescriptorPacker (libSceAgcDriver.prx)
  patch L4 descriptor_packer: 0x175fe50 -> GOT 0xa7eb500 (KytyL4DescriptorPacker) bytes=ff 25 aa b6 8 9 
  L4 counters: native_engine_functions_executed=0 statically_redirected_calls=1 pm4_packets_eliminated=0 guest_memory_dependencies_removed=1
L4 standalone tests passed
```

The fixture is explicitly synthetic (`synthetic_unused_nid`, GOT
`0xA7EB500`). Nothing here is evidence about the real title; it proves the
planner, the encoder and the fail-closed rules. The checks cover: env
parsing with `setenv`/`unsetenv` (empty/off/all/unknown/`name@nid`), GOT and
relative jump encoding round-trip including negative displacements, planner
accept/refuse cases (referenced import, partially referenced NID, missing
library, normalized library, missing NID, missing function, tiny/exactly-6-byte
function, matching/mismatching fingerprint, `NeedsImportSlot=false`,
duplicate import, multiple requests, disabled selection), descriptor packer
success and every error branch, flag-bit packing, the `flags&2 && base==0`
range length, range-check propagation, raw type-table lookup, the guest-ABI
entry output bytes and fail-closed sentinel, and counter snapshots/format.

---

## 5. Validation plan (for the build that follows)

1. **Static**: relink with `KYTY_L4_REDIRECT` unset and with
   `descriptor_packer@<nid>`; diff the produced ELF. Expect exactly one
   `.dynsym` name change, one `R_X86_64_JUMP_SLOT` symbol name change and one
   6-byte text patch. `--dry-run` must show the same plan.
2. **GDB, original VA**: the Linux executable is fixed at `0x400000` by
   default, so `0x175FE50` is the runtime VA. `break *0x175FE50`, continue,
   then `stepi` must land in the GOT jump (`jmp *0x…(%rip)`) and the next
   `stepi` in `KytyL4DescriptorPacker`. Confirm `$rdi` is the output pointer
   and `$rsi` the descriptor pointer at entry, and that `$rax` on return
   equals the guest result.
3. **Native counter**: `NativeDescriptorPacker` increments
   `native_engine_functions_executed`; a GDB breakpoint on the native symbol
   plus the counter must both fire the same number of times.
4. **Differential output**: run the same descriptor set through the guest
   function and the native one (a test harness can call the native function
   directly and capture the guest's 16-byte output); compare all 16 bytes for
   valid inputs and the return code for each error class. This is the
   correctness oracle, not the GDB hit.
5. **Reversibility**: unset the env var, relink again; the ELF must be
   byte-identical to the baseline (same inputs, same tools).
6. **No runtime recognition**: grep the runtime log for L3 shadow/token
   lines; a redirected call must not mint or match any token. The only
   decision is the relink-time table lookup.

What "statically redirected calls" counts: the number of guest entry points
whose entry was rewritten at relink time (one per applied plan patch). The
number of dynamic invocations is `native_engine_functions_executed`. Call
sites can be resolved with `CallSiteResolver` for reporting, but the patch is
at the entry, so every caller is covered without per-call-site patches.

---

## 6. Metrics

| Metric | L4-BOOT2 value | Where |
|---|---|---|
| native engine functions executed | incremented at each native implementation entry | `NoteNativeEngineFunctionExecuted`, `SnapshotCounts` |
| statically redirected calls | entry points actually patched (not planned) | pipeline `applied` count -> `AddStaticallyRedirectedCalls` |
| PM4 packets eliminated | 0 — the descriptor packer emits no PM4; deeper L4 passes will count here | `Pm4PacketsEliminated` (kept 0, never fabricated) |
| guest memory dependencies removed | one per applied redirect (guest VA mapping validation and guest canary reads no longer needed) | `AddGuestMemoryDependenciesRemoved(applied)` |

Counters are atomics and are reported through `FormatCounts`, so an A/B run
can print them per process. They are unit counts, not byte counts; the
descriptor entry's "memory dependencies removed" is deliberately a
conservative count of one per redirect.

---

## 7. Risks

* **ABI**: SysV register mapping is proven from the decompile, but the native
  entry must preserve the guest's callee-saved set and stack alignment. The
  guest-ABI entry now exists in `GuestAbi.cpp` (RDI/RSI, overlapped struct at
  `+0x0C/+0x14/+0x24`), but it is not yet compiled into a host module or
  dependency-installed (§3.5). A Windows x64 host build needs a register
  trampoline because its C ABI passes arguments in RCX/RDX.
* **Range-check semantics**: the guest calls `0x1764420(size-1, field2)` to
  validate a guest address range. The native default accepts because host
  pointers are already valid. If the callee has side effects beyond
  validation, the native path diverges. This is the main open contract gap.
* **Type table**: `RawDescriptorTypeTable` needs the real table bytes from
  the guest image (VA `0xA2C51A0`, `0xA2C5760`, `0xA2C5763`). They are not in
  the repo; production must snapshot them from the private dump, and a
  missing table must fail loudly, never default to a made-up success.
* **Import repurposing**: renaming a GOT slot changes every caller of that
  import, not just the target function. The planner requires every slot with
  that NID to be unused; the pipeline supplies `Unused` from the surviving
  reference list after the unused-NID filter. With filtering disabled nothing
  is unused, so L4 refuses instead of guessing.
* **Recompiled vs native shading boundary**: the redirect is at the function
  entry. Inlined copies of the function in the guest have no call site and
  are not redirected; function-pointer identity comparisons would change.
* **Intel lowering order**: entry patches are applied after lowering
  (`Conversion.cpp:114-118`); an entry that lowering already rewrote must be
  rejected by `CheckOverlaps`, not silently patched.
* **TLS**: the descriptor packer uses no TLS. Any future target with guest
  TLS (`fs`-relative) needs a separate TLS bridge; native C++ uses host TLS.
* **Canary**: the guest canary at `0xE3E9FA8` is bypassed by the native
  implementation, which relies on the C++ runtime's own stack protection.
* **Reversibility**: env unset means no renames and no patches; the hook is a
  single guarded block and `git revert` restores the baseline. No persistent
  state is written.

---

## 8. Next steps

1. Apply the §3.5 wiring in `libSceAgcDriver` (compile `GuestAbi.cpp`,
   install the type table/range check/guest-memory adapters).
2. Snapshot the real type table and record it in the private DB; add the
   entry-byte fingerprint.
3. Run the GDB and differential checks from §5.
4. Only then add a second target, and only after its contract has the same
   level of proof.
