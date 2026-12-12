# L4-BOOT / L4-BOOT2 / L4-RUNTIME / L4-RUNTIME2 / L4-RUNTIME3 / L4-RUNTIME4 / L4-RUNTIME5 / L4-RUNTIME6 — relink-time redirection of one small engine function

**Status:** experimental prototype, design + standalone-tested code, wired
into the relinker behind the env gate, and runtime-wired into
`libSceAgcDriver` (export, dependency install, observability). L4-RUNTIME2
fixes the runtime guest-memory access, corrects the redirect VA to the
relinker's input address space, and adds a fallback trampoline for a native
entry that cannot run. L4-RUNTIME3 falls back on every native error, restores
the complete volatile register state before the replay, and adds descriptor
probe mode. L4-RUNTIME4 adds the caller/stack context probe. L4-RUNTIME5 adds
the force-fallback A/B switch, the trampoline payload audit log, the
import-only control and the entry/continuation bytes in the probe.
L4-RUNTIME6 audits the appended import against the real PLT/GOT layout and
fixes the GOT-slot aliasing that made run C call the native entry with the
entry left unpatched (§3.11). No
emulator build, no GPU run, no game run in this workstream; the build and the
game run belong to the main session.
**Branch:** `experimental/engine-native-backend` (HEAD `58e5ece4ba`, wave-24,
when L4-RUNTIME6 was written)
**Markers:** `// L4-BOOT` for the original prototype, `// L4-BOOT2` for the
review fixes (real pipeline data, atomic apply, guest-ABI entry, packer and
overlap fixes), `// L4-RUNTIME` for the host-module wiring, `// L4-RUNTIME2`
for the guest-memory accessor, redirect-VA and fallback-trampoline fixes,
`// L4-RUNTIME3` for the ABI-state-preserving fallback and descriptor probe,
`// L4-RUNTIME4` for the entry-context probe, `// L4-RUNTIME5` for the A/B
isolation switches and trampoline audit, `// L4-RUNTIME6` for the PLT/GOT
aliasing audit and the safe-slot selection.
**Env gate:** `KYTY_L4_REDIRECT`, default unset = fully OFF.
**Probe:** `KYTY_L4_PROBE_DESC=1`, default unset = no probe.
**A/B controls (L4-RUNTIME5):** `KYTY_L4_FORCE_FALLBACK=1` forces the guest
trampoline and skips dependency install; `KYTY_L4_TEST_IMPORT_ONLY=1` keeps
the import append/rename but plans a zero-length entry patch. Both default
unset = normal behaviour.

L4-BOOT2 changes `core/relinker/relinker/src/pipeline/RelinkerPipeline.cpp`
(the hook region) and `core/relinker/CMakeLists.txt`; L4-RUNTIME additionally
changes `core/libs/prx/libSceAgcDriver/CMakeLists.txt` and adds
`core/libs/prx/libSceAgcDriver/KytyShim/src/L4Runtime.cpp`. Everything else
here is under `core/relinker/l4/`.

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

Line numbers are for the L4-BOOT2 review base (`2d0da91ada`); later
workstreams shift them. The L4-BOOT2 hook in §3.3 sits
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

**Address spaces (L4-RUNTIME2):** the database/Ghidra space and the runtime
(fixed-base Linux output) space agree: the packer is `0x175FE50` and the type
tables are `0xA2C51A0`/`0xA2C5760` there. The relinker plans against the
*unrebased* eboot, whose lowest load is at 0 and which the patcher places at
the `0x400000` fixed base, so the same packer is `0x135FE50` in the L4 redirect
table. Mixing the two spaces is what patched the wrong function in wave 20
(§3.6, §3.7).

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

**The callee `0x1764420` (L4-RUNTIME correction):** it is not a guest-address
mapping probe. Its disassembly (private findings
`RE5/work/helper_callee_1764420.txt`) is a type/field2 consistency check over
the *same* type-index table at `0xA2C51A0`:

* `type > 0xB6` -> `0x8A6C001B`;
* `raw = table[type]`; `raw > 0x3C` -> `0x8A6C001C`;
* with `bit = 1 << raw`, each 3-bit group of `field2` (bits 0..2, 3..5, 6..8,
  9..11) whose value is 5/6/7 selects a mask
  (`0x079403BF800F7FE8`, `0x0400033F800F77C0`, `0x000238800E5700`);
  if `bit` is absent from a selected mask -> `0x8A6C0011`;
* otherwise 0, after storing `(type, field2)` into the caller-local struct
  at `RDI`.

The packer calls it as `0x1764420(&local, type, field2)` (`RDI` local, `RSI`
type, `RDX` field2; `0x175FF41..0x175FF53`) and discards the local. The native
range check therefore takes `(type table, type, field2)`, not a range size.

**Side effects:** validates, calls `0x1764420`, and on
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
| `include/l4/GuestAbi.hpp` | guest-ABI entry declaration, installed dependencies, observer, sentinel |
| `src/GuestAbi.cpp` | `extern "C"` guest-ABI entry reading the overlapped descriptor |
| `tests/L4StandaloneTests.cpp` | standalone asserts and the dry-run printer |
| `KytyShim/src/L4Runtime.cpp` (L4-RUNTIME) | shim-side install: type-table snapshot via guest memory, guest-memory adapters, throttled `[kyty-l4]` log |

`core/relinker/relinker/src/pipeline/RelinkerPipeline.cpp` owns the hook
region and `core/relinker/CMakeLists.txt` registers the L4 sources and the
standalone test. The hook translation unit passes a
`-fsyntax-only -Wall -Wextra` check and the L4 test TU compiles and runs with
the system compiler (no emulator build was run).

### 3.2 Selection and planning

`KYTY_L4_REDIRECT` accepts `off`/`0`/unset (no redirects), `all`, or a
comma/space separated list of table names. A bare `name` appends a new
`JUMP_SLOT` import for the native symbol (L4-DIAG, the default strategy);
`name@<nid>` instead names an existing import slot to repurpose. Unknown
names throw (`std::invalid_argument`), never silently succeed.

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
of range. For the appended-import strategy it also refuses when the pipeline
cannot validate a free GOT slot (not in a writable `PT_LOAD`, targeted by a
relocation, not linker fill). Every refusal is a diagnostic and leaves the
image unchanged (fail closed). `ImportSlot::Unused` is supplied by the
pipeline from the surviving reference list, never hard-coded.
`FunctionRange::RangeKnown` (L4-DIAG) separates "no range derived" from a
genuinely zero-sized function.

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
  (`Nid = Nid::ComputeNid(NewSymbol)` so the name matches the host module's
  patched export exactly, `Library =` the canonical needed-library spelling);
* when the filter removed the repurposed slot, re-adds it at the end of the
  `.rela.plt` table (and increments the slot count) so the loader still fills
  the GOT slot the entry jump targets;
* adds only applied patches to the counters.

`GamePatch::CheckOverlaps` already receives `result.Patches`
(`Conversion.cpp:131`), so the entry patch is checked against Intel
trampolines and game patches.

### 3.4 Native implementation

`NativeDescriptorPacker` mirrors §2.1 with the type table and range check as
explicit dependencies (the range check receives the same type table so it can
mirror `0x1764420`):

```cpp
std::uint64_t NativeDescriptorPacker(
    const DescriptorFields& descriptor,
    PackedDescriptor& output,
    const DescriptorTypeTable& types,
    DescriptorRangeCheck rangeCheck);
```

`RawDescriptorTypeTable` reproduces the decompiled table arithmetic over
injected bytes. `NativeDescriptorRangeCheck` reproduces `0x1764420` exactly
(type bound, raw bound, the four field2 class masks) over the installed type
table; it returns `0x8A6C001B`/`0x8A6C001C`/`0x8A6C0011` for the same inputs
and has no side effect because the guest's local write is discarded by the
packer. `NativeDefaultNoopCallback` ignores its argument and counts one
native execution.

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
`InstallGuestAbiDependencies({typeTable, rangeCheck, memoryOps, observer})`.
Without a type table the entry fails closed with `DescriptorErrorUnavailable`
(`0x8A6C0001`, an L4 sentinel the guest function never returns).

#### L4-RUNTIME wiring (applied)

1. **Build registration.** `core/libs/prx/libSceAgcDriver/CMakeLists.txt`
   adds `GuestAbi.cpp`, `NativeDescriptorPacker.cpp` and `Redirect.cpp` to
   `libSceAgcDriver` (non-`ANYPS5_KYTY_DLL` builds) and
   `core/relinker/l4/include` to its include directories.
   `KytyShim/src/L4Runtime.cpp` is picked up by the existing
   `KytyShim/src/*.cpp` glob.
2. **Dependencies.** `L4Runtime.cpp` snapshots `0xB7` qwords at `0xA2C51A0`
   and `0x40*10` bytes at `0xA2C5760` through `TryReadGuest` (L4-RUNTIME2):
   a direct copy when `IsFullyMapped` proves the guest mapping is readable,
   otherwise `TryReadBacking` (the PRX's own guest-backing read, not a
   private-DB copy). The type tables live in the statically loaded executable
   image, which the libkernel backing tables do not track, so the direct read
   is the path that succeeds there. It builds a `RawDescriptorTypeTable` over
   the snapshot, installs `NativeDescriptorRangeCheck`, and installs
   `TryReadGuest`/`TryWriteGuest` adapters for the descriptor reads and the
   16-byte output write. A failed read throws; the entry falls back to the
   guest code when the relinker preserved its displaced bytes (L4-RUNTIME2,
   §3.7) and otherwise returns the fail-closed sentinel and retries on the
   next call.
3. **When.** Installation is lazy on the first redirected call: the entry
   calls a weak, hidden `KytyL4EnsureDependencies` hook (defined by
   `L4Runtime.cpp`, absent in the standalone tests) when no table is
   installed. At that point the guest is running, so the table is mapped;
   module-load time would be an ordering guess.
4. **Export.** No explicit alias is needed: the plain `extern "C"` export is
   NID-patched to `SHA1("KytyL4DescriptorPacker" + suffix)`, and the renamed
   import computes the same NID (`Nid::ComputeNid` ignores the library name).
   Proven from code: every PRX export goes through
   `nid_patcher` (`core/libs/CMakeLists.txt:259-264`); defined non-local
   `.dynsym` entries become exports (`ElfNidPatcher.cpp:489-503`) and are
   renamed by `ResolveNids` (`NidResolver.cpp:46-87`, `ComputeNid` at `:85`);
   the loader tries the
   raw name, then `NID(name)`, then the `#guest` variants
   (`DynamicLoader.cpp:210-221`); the relinker writes
   `ref.Nid = Nid::ComputeNid(NewSymbol)` (`RelinkerPipeline.cpp:766-800`)
   into the import's `.dynsym` name. The NID (not the plain C name) is
   required because the Linux loader resolves the executable's `DT_NEEDED`
   imports by exact name, and the patched PRX exports the NID; the guest
   `FindSymbol` path then finds it as the raw name.
   For `KytyL4DescriptorPacker` the computed NID is `4wEPd7vQqB0`
   (`Nid::ComputeNid`, verified against the real implementation), so the
   patched PRX exports `4wEPd7vQqB0` and the import is renamed to it.
5. **Observability.** `L4Runtime.cpp` installs a `DescriptorObserver` that
   prints a throttled stderr line (first four calls, then every 256th):
   `[kyty-l4] native descriptor packer executed n=… type=… field2=… stride=…
   size=… flags=… out=… result=… native_counter=…`. The install itself logs
   `[kyty-l4] dependencies installed …` once. The relinker hook also logs
   `L4 redirect: applied=…/… L4 counters: …` when the env gate selects it.

### 3.6 L4-DIAG: the first real-title run and the import selection fix

The first direct run on the real guest executable
(`/mnt/hdd/anykyty-test/phase8-20261208/integration/relinker-l4-direct.log`,
`KYTY_L4_REDIRECT=descriptor_packer`, rc=0) produced no L4 lines because the
executed `/home/reng/arch-work/anykyty-runs/2026-12-06-gta6/opt/relinker`
was built before the L4 sources landed: `strings`/`nm` find neither
`KYTY_L4_REDIRECT` nor any `L4::` symbol in it (mtime 2026-12-09;
`core/relinker/l4` was committed 2026-12-11). The hook was not in that
binary, so no planner condition was evaluated.

With a relinker built from this tree the real executable gives:

* **Function range:** there is no exact `.eh_frame` FDE start and no
  `STT_FUNC` dynsym export at `0x175FE50`. The address lies inside the merged
  FDE `0x175AB60..0x1761030`. The old code reported `target is 0 bytes` and
  refused. L4-DIAG falls back to the containing FDE, narrowed by the contract
  size (424): `L4 range descriptor_packer: VA 0x175fe50 size=424
  source=eh_frame-containing+contract`.
* **Import selection:** the executable imports six symbols from
  `libSceAgcDriver.prx` (PLT GOT `0xA3EB480`, `0xA3EB488`, `0xA3EB500`,
  `0xA3EB508`, `0xA3EB510`, `0xA3EB518`). At filter level 0/1 every PLT slot
  survives, so no slot is `Unused` and a repurpose is refused:
  `L4 descriptor_packer: import X-Nm5KLREeg is still referenced; refusing to
  repurpose it`. Strict level 2 also keeps all 736 references
  (`Strict filtering total: 736 -> 736`) and then aborts in PLT compaction
  (`FAIL: Strict filter: canonical PLT thunk was not found (offset
  0xa3eb3f0)`), so this title has no unused import to take.
* **Chosen strategy (c): append.** The pipeline validates the 8-byte linker
  fill immediately after the last PLT GOT slot (`0xA3EB700`): it is inside an
  original writable `PT_LOAD`, targeted by no `RELA`/`JMPREL`/`RELR`
  relocation, and holds `ff ff ff ff ff ff ff ff`. A new `JUMP_SLOT` at
  `.rela.plt` index 730 with dynsym name `4wEPd7vQqB0` is appended; no
  existing import is renamed and all existing PLT indices are unchanged. The
  slot search fails closed with a diagnostic when any condition does not
  hold, so a title with a different GOT layout is refused rather than
  guessed.
  **Correction (L4-RUNTIME6):** `0xA3EB700` is not linker padding. It is the
  `-1` terminator of a csu-style pointer walk (runtime `0x400045`/`0x400062`:
  start `0xA7ED960`, walk down, stop at the first `-1`). The loader wrote the
  native address over the terminator, so the walk called the native entry
  even with the entry patch disabled. The slot is now rejected as a sentinel
  and the appended `JUMP_SLOT` goes to the zero-filled segment tail
  (`0xA3EFFF8`) instead; see §3.11.

Result with the final binary (`--winelib` so guest VAs are not shifted by the
Linux fixed base):

```
L4 range descriptor_packer: VA 0x175fe50 size=424 source=eh_frame-containing+contract
L4 new import slot: 0xa3eb700
L4 appended import: 4wEPd7vQqB0 (libSceAgcDriver.prx) GOT 0xa3eb700 rela 0xabf14c8
L4 redirect: applied=1/1 L4 counters: ... statically_redirected_calls=1 ... guest_memory_dependencies_removed=1
```

`0x175FE50` now starts with `ff 25 aa b8 c8 08` (`jmp [rip+0x08c8b8aa]` =
GOT `0xA3EB700`) and `nm -D` lists `U 4wEPd7vQqB0`. In the default fixed-base
output the whole image is rebased by `+0x400000`, so the same patch is at
`0x1B5FE50` and targets GOT `0xA7EB700`; checking `0x175FE50` there shows the
untouched prologue and is not a valid check of the fixed-base output.

Reversibility: with `KYTY_L4_REDIRECT` unset the same binary and inputs
produce SHA-256
`a5881357be8690c22891574fc2b254fa6c7723cdeb7c434549b4f3d248ef1eba`,
byte-identical (`cmp`) to the `app.elf.pre-l4` backup and to the earlier
`app.elf.new`/`app.elf.l4test` outputs. The L4 run differs.

**Correction (L4-RUNTIME2):** the conclusion above that the redirect was
correct is wrong. `0x175FE50` is the database *and runtime* VA; the relinker
input VA is `0x135FE50`. The patch verified above landed at input
`0x175FE50`, i.e. runtime `0x1B5FE50`, an unrelated function. The `--winelib`
check looked at the same input VA and therefore also "succeeded" against the
wrong entry. See §3.7.

### 3.7 L4-RUNTIME2: guest memory, redirect VA and failure fallback

**Run 0x70726f681a evidence** (`/mnt/hdd/anykyty-test/phase8-20261208/gameplay/input-0x70726f681a/game.log`):

```
L4 redirect: applied=1/1 ... statically_redirected_calls=1
[kyty-l4] dependency install failed n=1: L4: guest read failed
[libc] unhandled exception 'St13runtime_error' thrown from 0x7ffff6f21b25
terminate called after throwing an instance of 'std::runtime_error'
  what():  sceAgcDcbSetFlip: misaligned command buffer
```

**1. `guest read failed`.** `L4Runtime.cpp` read the type tables through
`Libs::LibKernel::Memory::TryReadBacking`. `TryReadBacking`
(`MemoryBacking.cpp:1125`) first requires `Shim::IsBacked`, which only covers
pages tracked by the libkernel backing tables. The statically loaded main
executable image has no such backing entry even though its VAs are mapped and
readable, so the read was refused (`0xA2C51A0` is in the executable's
read-only `PT_LOAD`). Fix: `TryReadGuest` reads directly when `IsFullyMapped`
is true (the same TOCTOU-bounded pattern as the PM4 walkers,
`EntryGpu.cpp:2113/2622`), and keeps `TryReadBacking` as the fallback; writes
keep the backing path first and use a direct copy only when fully mapped.

**2. Redirect VA.** The L4 table stored the database VA `0x175FE50`. The
pipeline plans in eboot VAs (`RelinkerPipeline.cpp` reads the executable
segments with their input `MappedAddress`), so it found the merged FDE that
merely contains `0x175FE50` and patched an unrelated entry. At the correct
`0x135FE50` the packer has an exact `.eh_frame`/dynsym range:
`L4 range descriptor_packer: VA 0x135fe50 size=424 source=eh_frame/dynsym`
(the old run said `VA 0x175fe50 size=424 source=eh_frame-containing+contract`).
The table now stores the input VAs and §2.1/§3.6 note the mapping.

**3. Sentinel is not handled by the callers.** The four decompiled callers
(`0x93573A0`, `0x2C6E940`, `0x2F90380`, `0x93515B0`) call the packer and
discard RAX (e.g. `func_0x0135fe50();`), and the guest itself writes the
16-byte output only on success. A fail-closed sentinel therefore leaves the
caller's output buffer unwritten, and the caller feeds it into command-buffer
construction. The crash string appears in no other run of the corpus (a
recursive grep of `phase8-20261208/**/game.log` finds only this run and its
bench copy, which are the same file), so the flip crash is L4-induced.

**Fallback trampoline.** The relinker now preserves the displaced entry bytes
after the function range, in the verified `0xcc` fill:

* it requires `entry + function size` to be at least 8 bytes of `0xcc` in the
  executable segment, not overlapping another patch, and
* it requires the displaced 6-byte prefix to be a whole instruction sequence
  (decoded with the relinker's own scanner), and
* writes `'L', 6, <6 entry bytes>` there (runtime `0x175FFF8`:
  `4c 06 55 48 89 e5 41 57`).

At install, `L4Runtime.cpp` reads that payload and builds an executable page
(`mmap` + `mprotect`, or `VirtualAlloc`) with:

```
55 48 89 e5 41 57              ; the displaced entry bytes
ff 25 00 00 00 00             ; jmp qword ptr [rip+0]
<absolute entry+6>            ; back to the first untouched instruction
```

`GuestAbi.cpp`'s entry is a naked SysV function: it saves RDI/RSI in
R12/R13, calls the implementation, and when the native path could not run
(L4-RUNTIME2: returns `EntryResult{DescriptorErrorUnavailable, fallback=1}`)
it restores the exact entry state and jumps to the trampoline. L4-RUNTIME3
extends the fallback to every non-success result and restores the complete
volatile register state (§3.8). The absolute jump back is
needed because the trampoline lives in a host allocation far outside rel32
range. Without a published payload the behaviour is unchanged (sentinel).

**Relinker dry-run evidence** (relinker-only build, `ANYPS5_RELINKER_ONLY`,
no emulator build; real eboot):

```
L4 range descriptor_packer: VA 0x135fe50 size=424 source=eh_frame/dynsym
L4 new import slot: 0xa3eb700
L4 appended import: 4wEPd7vQqB0 (libSceAgcDriver.prx) GOT 0xa3eb700 rela 0xabf14c8
L4 fallback: 0x135fff8 holds 6 displaced entry bytes
L4 redirect: applied=1/1 ... statically_redirected_calls=1 ...
```

Output bytes (runtime VAs): `0x175FE50: ff 25 aa b8 08 09` =
`jmp [rip+0x0908b8aa]` = GOT `0xA7EB700`; `0x175FFF8:
4c 06 55 48 89 e5 41 57`. With `KYTY_L4_REDIRECT` unset the output is
byte-identical (`cmp`) to the pre-change baseline.

**Standalone verification** (no emulator): the L4 standalone tests pass, the
L4 sources link as a `-fPIC` shared object with only `KytyL4DescriptorPacker`
exported, and a host harness that installs no type table but a synthetic
trampoline over a real prologue returns the guest continuation's value
(`0x1234`) with an intact stack.

**Residual risks:** the fallback depends on the 8-byte `0xcc` padding after
the function and on the 6-byte prefix being whole instructions (both checked,
otherwise no fallback is published); the entry state restore assumes SysV
x86-64 (the Windows entry keeps the sentinel path); the stored payload is not
checksummed (the `'L', 6` marker plus the instruction check are the guard);
and the direct guest read keeps the existing TOCTOU bound of every direct
guest access in the shim.

### 3.8 L4-RUNTIME3: register-faithful fallback, probe mode and the first-call evidence

**Run 0x70726f6821 evidence** (`/mnt/hdd/anykyty-test/phase8-20261208/gameplay/input-0x70726f6821/game.log:31470-31471`, terminate at `:31622`):

```
[kyty-l4] dependencies installed type_table=0xa2c51a0 entries=0xa2c5760 range_check=native guest_memory=direct/backing fallback=0x7eff01afa000
[kyty-l4] native descriptor packer executed n=1 type=0xdb854806 field2=0x8d484775 stride=0xe33b4f3d size=0x51bb750358d4806 flags=0xfe out=0xebc3288 result=0x8a6c0010 native_counter=1
...
  what():  sceAgcDcbSetFlip: command buffer exhausted
```

`result=0x8a6c0010` is the type gate (`type > 0x4D`).

#### ABI audit of the naked entry

Entry state is SysV: on entry `RSP ≡ 8 (mod 16)`, RDI = output, RSI =
descriptor, RAX undefined, RBX/RBP/R12-R15 and RSP callee-saved.

* **Stack alignment.** L4-RUNTIME4 uses six pushes (RBP, RBX, R12-R15) and
  `sub $0x188, %rsp`. `0x188 = 392 ≡ 8 (mod 16)`, so after `8 - 0 - 8` the
  stack is `0 (mod 16)` immediately before `call`; the callee sees `8`, as
  required. The L4-RUNTIME2/RUNTIME3 frame (`0x158`) had the same property.
* **Callee-saved registers.** RBP/RBX/R12/R13/R14/R15 are saved by the entry
  and popped on both exits. RDI/RSI are kept in stack slots (0x20/0x18), not
  in R12/R13 (the earlier "R12/R13 hold RDI/RSI" note described a draft entry
  that was not committed); the C++ implementation preserves RBX/R14 by the
  ABI. RSP is restored to the entry value on both paths (`add $0x188`, six
  pops).
* **The implementation sees the original RSI.** RDI/RSI are not written
  between entry and `call KytyL4DescriptorPackerImpl`; only copies go to
  R12/R13.
* **Red zone.** The entry and the guest target are both non-leaf (the guest
  calls `0x1764420`), so no caller can keep red-zone data live across the
  call. The trampoline starts from the entry RSP and replays the prologue, so
  the guest's own red-zone use is unchanged.
* **Gap found and fixed.** L4-RUNTIME2 restored only RDI/RSI and the
  callee-saved set before the replay. The guest packer's early error path
  touches only RBX, R14 and RAX: it leaves RCX, RDX, R8-R11 and all XMM
  registers at their entry values. Callers built with interprocedural
  register allocation can rely on that preservation. L4-RUNTIME3 saves and
  restores all SysV volatile registers (RAX, RCX, RDX, RSI, RDI, R8-R11 and
  XMM0-15) around the implementation: on the native return path everything
  except RAX (the result); on the fallback path everything, so the replay
  starts from exactly the normal-call state. Residual: YMM upper halves (the
  legacy SSE restores leave them as the implementation left them), MXCSR
  status bits, and the x87 stack.
* **Observer safety.** `Observe` is now called inside its own try/catch; a
  diagnostic must never unwind through the naked entry.

#### Error-path analysis (`LAB_0135ffdb`)

From `findings/GHIDRA/decompiled/0175fe50_descriptor_packer.c`:

```
LAB_0135ffdb:
  if (*plVar4 != lVar2) { func_0x08f68a00(); /* no return */ }
  return uVar6;
```

`plVar4 = _DAT_0a3e9fa8` and `lVar2 = *plVar4` are loaded in the prologue.
The block is a stack-canary check followed by a single return. It writes
nothing to the output, changes no other state, and is reached by every error
branch (type, size, stride, null base, alignment, helper result). The native
implementation's error returns also leave the output untouched, so the return
value and the output buffer are semantically identical between guest and
native for every error class. The only guest/native differences on that path
are the register clobber profile (above) and that the native path skips the
canary check (the C++ runtime has its own stack protection).

#### Type read (re-examined, no change)

The guest reads a **full dword** at `RSI+0x0C`:
`uVar5 = *(uint *)((longlong)unaff_RSI + 0xc); if (0x4d < (ulonglong)uVar5)`
(disassembly `mov ebx, dword ptr [rsi+0xc]; cmp rbx, 0x4d; ja`). The
L4-RUNTIME2 change to a `uint32_t` type read (high dword of the qword at
`+0x08`) is correct; a 16-bit read would accept `0x10000|small` values the
guest rejects. `NativeDescriptorPacker` documents this at the gate.

#### First-call descriptor evidence

The five logged fields match the bytes at guest VA `0x41AA930` exactly, byte
for byte: `type` is the dword at `+0x0C`, `field2` at `+0x10`, `stride` at
`+0x14`, `size` at `+0x18`, `flags` at `+0x24`. `0x41AA930` is a real guest
function prologue (`push rbp; mov rbp,rsp; ...`), and `out=0xEBC3288` lies in
the zero-filled BSS part of the executable's writable LOAD. So the first
native invocation was not a normal descriptor call: RSI was a code address
and RDI a global object.

The redirect itself is correct in the run's `app.elf`
(`/mnt/hdd/anykyty-runtime/2026-12-06-gta6/run/app.elf`, modified just before
the run): `0x175FE50: ff 25 aa b8 08 09` = `jmp [0xA7EB700]`, the
`.rela.plt` entry 730 is `R_X86_64_JUMP_SLOT 4wEPd7vQqB0 + 0` at
`0xA7EB700`, and no other relocation targets that slot. The call therefore
entered through the patched entry, and some caller passed these arguments.

Two consequences worth recording:

* These arguments are independent of L4. A normal run reaches the same call
  with the same values, and the guest returns the same `0x8a6c0010`. So this
  call alone does not explain why only the L4 run crashes.
* The earlier blanket statement that all callers discard RAX is not true:
  e.g. `0x43D346` does `test eax,eax; jne 0x4315C8` and `0x35DD873` does
  `test eax,eax; jne 0x35DDC02`. Several callers do handle the error; others
  do not.

Identifying the caller of this invocation is the open question for the main
session (probe + a GDB breakpoint on the entry, §5.2).

#### Fallback diff

| | L4-RUNTIME2 | L4-RUNTIME3 |
|---|---|---|
| Fallback condition | `result == DescriptorErrorUnavailable` | `result != DescriptorOk` (any error) |
| Registers restored | RDI/RSI + callee-saved | all volatile GPRs + XMM0-15 + callee-saved |
| Counters | `native_counter` only | `native_counter` (all invocations that reached the packer), `fallback_counter` (replays), `success_counter` (DescriptorOk) |
| Log | executed line | executed line + `[kyty-l4] fallback reason=0x%08x n=%llu fallback_n=%llu success_n=%llu` (first 4 fallbacks, then every 256th; `n` is the invocation ordinal, `fallback_n` the fallback ordinal) |

`native_counter` remains `L4::SnapshotCounts().NativeEngineFunctionsExecuted`:
one per invocation that reached `NativeDescriptorPacker` (including calls that
then fail the type gate). `fallback_counter` and `success_counter` are
L4Runtime-local atomics. Invocations that fall back because no type table
could be installed do not reach the packer and are counted only by
`fallback_counter`.

#### Probe design

`KYTY_L4_PROBE_DESC=1` enables two throttled stderr lines per invocation
(first 32, then every 64th), written before interpretation and after the
packer:

```
[kyty-l4-probe] n=1 entry out=0x... desc=0x... desc28=<0x28 raw bytes hex> out16_before=<16 bytes hex>
[kyty-l4-probe] n=1 exit  out=0x... desc=0x... out16_after=<16 bytes hex> result=0x...
```

Reads go through the installed guest-memory ops, are skipped when memory is
not readable, and never throw. Analysis plan: the entry dump is the exact
0x28 bytes the guest would see, so it can be replayed offline against the
decompile semantics (`0175fe50_descriptor_packer.c`); `out16_before` versus
`out16_after` shows whether the native path wrote the output; a descriptor
whose fields match a guest code address identifies a non-packer caller
immediately. The probe is diagnostic only and does not change the pack path.

#### Predicted signature for the next run

With fallback on any error and the probe enabled, the first invocation is
expected to print:

```
[kyty-l4-probe] n=1 entry ... desc28=554889e55350488b1d5b3be306...
[kyty-l4] fallback reason=0x8a6c0010 n=1 success_n=0
[kyty-l4] native descriptor packer executed n=1 type=0xdb854806 ... result=0x8a6c0010 native_counter=1 fallback_counter=1 success_counter=0
[kyty-l4-probe] n=1 exit ... out16_after=<unchanged> result=0x8a6c0010
```

and then the guest packer runs with the same arguments and returns the same
`0x8a6c0010` to the caller. The prediction is **no terminate from this call**:
either the caller handles the error, or the crash was caused by the native
path's register clobber divergence (now removed). The remaining risk is that
the caller expected the function at `0x41AA930` to have run (a hijacked
callback): then neither the native packer nor the guest packer fallback does
what it wants, and the crash would persist. The probe descriptor is what
distinguishes these cases.

#### Verification (no emulator build)

* The L4 standalone test TU compiles and runs with the system compiler:
  `L4 standalone tests passed`. It now includes a synthetic-trampoline case:
  the naked caller loads sentinels into RDX/RCX/R8/XMM0, the entry sees a
  descriptor with type `0x4E`, falls back to generated machine code that
  records the registers it sees and returns `0x1234`. The test asserts the
  return value, RDI/RSI equal to the original arguments, volatile-register
  restoration before the replay, and volatile-register preservation for the
  caller on both the fallback and the native success path.
* `GuestAbi.cpp` still links as a `-fPIC` shared object with only
  `KytyL4DescriptorPacker` in the dynamic symbol table.
* No emulator build, no GPU run, no game run was performed.

#### Risks

* The fallback replay still uses the trampoline built from six displaced
  bytes; if the caller was not a packer caller, the guest packer will make the
  same "wrong" decision the native path did, and the real problem is the
  caller/redirect (see above).
* Full volatile restoration covers GPRs and XMM but not YMM upper halves,
  MXCSR status, x87, or AVX-512 state.
* The probe is throttled and reads guest memory; a bogus descriptor prints as
  unreadable rather than faulting, but a race with another thread writing the
  descriptor can still show a torn snapshot (it is diagnostic).

### 3.9 L4-RUNTIME4: entry context, the caller table and 0x41AA930

**Run 0x70726f6822 evidence** (wave 22):

```
[kyty-l4-probe] n=1 entry out=0xebc3288 desc=0x41aa930 desc28=554889e55350488b1d5b3be306...
out16_before=c0832204000000007832bc0e00000000
[kyty-l4] fallback reason=0x8a6c0010 n=1 fallback_n=1 success_n=0
```

`0x41AA930` is a function prologue, not a descriptor: the five logged fields
are the bytes of its code (`desc28` starts `55 48 89 e5 ...`). `out=0xEBC3288`
is a 16-byte object in the writable LOAD whose first qword is a code pointer
(`0x42283C0`). The guest error path (`LAB_0135ffdb`) only checks the canary and
returns, so for the same arguments the guest returns the same `0x8A6C0010`;
the terminate (`sceAgcDcbSetFlip: invalid command buffer cursors`, and
`command buffer exhausted` in the previous run) must come from the caller's
state, not from the packer's return value.

#### Entry-context probe

`EntryContext` (7 qwords) is built by the naked entry before the C++ call and
passed as the third argument (RDX); `ProbeEntry` logs it:

* RAX at entry (`0x150`) - caller-visible, undefined on entry.
* RSI at entry (`0x158`), copied from the saved slot `0x18`.
* the return address `[RSP]` at entry (`0x160`) and the four qwords above it
  (`0x168..0x180`).
* `ret_off = ret - 0x400000`, the relinker-input VA. The dump, the database
  and the GHIDRA decompiles are in the *runtime* VA space, i.e. `ret_off +
  0x400000` (the fixed executable base).

**Frame arithmetic.** The entry does six pushes (`0x30`) and then
`sub $0x188`, so the entry RSP is `rsp + 0x1B8`: `0x188..0x1B0` are the saved
R15,R14,R13,R12,RBX,RBP and only `0x1B8` is the return address (`0x1C0..0x1D8`
are the four caller stack qwords). A draft in the working tree read `0x188`
and would have logged the caller's R15 as `ret`; the corrected probe reads
`0x1B8..0x1D8`. Verified with a temporary host harness (no emulator): the
probe printed `ret=0x40b435` and `stack=[0x7ffd...,0x41aa930,0x0,0x0]`, exactly
the instruction after the harness call and its real stack arguments.

**RSI provenance.** The naked entry stores `%rsi` at `0x18` before anything can
clobber it (the store is the only RSI use) and passes RSI unchanged to
`KytyL4DescriptorPackerImpl`; both exits restore RSI from `0x18`. The compiled
implementation moves RSI to RBX (callee-saved) and the probe reads it from
there across the `ProbeEntry` call. It is not read from R13 (R13 holds the
`ProbeEnabled` flag); `desc_saved_mismatch` is printed if the implementation's
value ever differs from the saved entry RSI. The entry cannot turn a
descriptor into a code pointer: a logged `0x41AA930` is what the caller
passed.

#### Static caller table

All direct transfers to `0x175FE50` were scanned in `images/executable.bin`
(VA = 0x400000 + file offset): **324 `E8 rel32` call sites in 95 functions,
no `E9` tail jumps**, and no indirect reference to `0x175FE50` anywhere in the
image (no 8-byte pointer, no RIP-relative LEA, no immediate). The continuation
is `call VA + 5`. Function ranges come from the `.eh_frame_hdr`/FDE data at
`0x936C000` (275856 ranges). Compact index (`function_start count
continuations`):

```
004227e0   2  43d34b 44085c
00490c10   1  491259
00d252f0   1  d253af
01742de0   1  1742f59
0175e150   1  175e314
0175f430   1  175f9df
0175fd60   1  175fe1d
01760000   1  17601f6
01774f10   1  1775488
01775960   1  1775aa9
01fcadb0   1  1fcb2b2
028a0420   6  28a0c3b 28a2127 28a2974 28a2a73 28a2f1f 28a317b
029d21d0   1  29d2262
02c6e940  14  C_host       2c6ef9b 2c6f04e 2c6f246 2c6f421 2c6f6c3 2c6f712 2c6fa45 2c6faae 2c6fd02 2c6fdb2 2c6ffb0 2c7023d 2c70443 2c70492
02f90380  15  B_host       2f905b7 2f90606 2f907e9 2f909ec 2f90be9 2f90ddf 2f90fe2 2f9122e 2f9127d 2f91460 2f91659 2f91852 2f91a1e 2f91c17 2f91e17
032854f0   1  3285567
035dd2e0   5  35dd44a 35dd578 35dd677 35dd753 35dd878
03d1e840   1  3d1ed0f
0674e710   2  674e917 674ec49
0674f130   1  674f360
068060f0   2  6808605 68086d4
08917ca0   5  891a258 891a2f5 891a53f 891a5a0 891a605
0892fe10   1  8930547
08935b30   1  893642d
08936da0  14  8937d45 8937db1 8938366 8938417 893866e 893896a 8938e6a 8938f25 8939161 893937e 893967c 89396d5 8939bd0 8939c29
0893af10  15  893b4fd 893b552 893b74f 893b9b8 893bbcf 893be29 893c092 893c539 893c58e 893c788 893c9de 893cc34 893ce49 893d09f 893d305
0894f070   1  894f188
0894fdc0   1  894fed5
08951860   1  895193e
0932ac40   2  932aca4 932ace6
0932bdd0   2  932bea7 932bf3b
0932c3c0   2  932c488 932c507
0932cbe0   2  932ccb7 932cd1b
0932d3e0   1  932d44e
0932d590   2  932d733 932d791
0932e530   4  932e613 932e66f 932e8af 932e936
0932f280   2  932f2fb 932f359
0932f5a0   2  932f635 932f69d
0932f7d0   2  932f865 932f8cd
093317b0   4  9331974 9331b63 9332107 9332151
093323d0   5  9332732 933279a 93327f8 9332a11 9332a75
09332c20   1  9332cd1
09333280   2  9333444 933349f
09333790   1  9333949
09333e80   1  9334039
09334570   1  93345f1
09334790   2  933484d 93348b3
09334b20   1  9334bcb
09334fa0   1  933501a
09335870   2  9335b00 9335b53
09335db0   2  93366c9 9336888
09336f90  10  9337a89 9338256 933833d 9338522 9338598 93394aa 9339c6e 9339d55 9339f18 9339f92
0933ac10  10  933b6f9 933bed1 933bfb8 933c19d 933c213 933d0e1 933d8a5 933d98c 933db4f 933dbc9
0933e7b0   4  933e974 933eb63 933f10e 933f158
0933f3d0   5  933f732 933f79a 933f7f8 933fa11 933fa75
0933fc20   1  933fcd1
09340280   2  9340444 934049f
09340790   1  9340949
09340e90   1  9341049
09341590   1  9341611
093417b0   2  934186d 93418d3
09341b30   1  9341bdb
09341d90   1  9341e0e
09342500   1  934328c
093434f0   1  9344029
09344280   1  9344310
093446c0   2  934483d 9344ace
09344f50  29  93466b9 9346715 9346771 93467cd 9346829 9346879 93468d5 9346931 93470cb 9347168 93471d9 9347247 934756e 9347639 93478b9 9347e84 9347efa 93481c5 9348234 9348718 9348789 9348de1 9348e45 9348ebf 9349183 934942f 934ac86 934af41 934b479
0934bb90   6  934bc97 934bcfd 934bd5f 934c7d1 934c834 934c890
0934ce50   2  934d013 934d080
0934dc50   2  934dcdf 934dd37
0934df30   2  934dff7 934e066
0934e260   3  934e817 934eb78 934f473
0934f720   1  934f79e
0934f910   3  934f9a9 934fa07 934fa62
0934fcb0   2  934fd82 934fdd2
093510c0   2  9351149 9351368
093515b0  29  grandparent  9352caa 9352d04 9352d5e 9352db8 9352e12 9352e61 9352ebb 9352f15 9353696 935372e 935379d 9353809 9353b2b 9353bf6 9353e6d 9354441 93544b7 93547a4 9354813 9354c82 9354cf6 9355352 93553b9 9355430 93556f3 935599e 93567d6 9356a89 9356ee9
093573a0   3  old_fb3c    935796f 9357c0f 935856b
09359060   1  93591ce
09359a10   1  9359b6a
09359f20  12  935b0f1 935b14a 935b1a3 935b1fc 935b24a 935b2a3 935b2fc 935b74d 935b7d9 935b83b 935b89a 935b8f9
0935bca0  12  935ce71 935ceca 935cf23 935cf7c 935cfca 935d023 935d07c 935d4cd 935d559 935d5bb 935d61a 935d679
0935da20   2  935deba 935e248
0935e460   1  935e4d4
0935e780   8  935e819 935e871 935ea6c 935ead2 935eb34 935f68d 935f6f2 935f750
0935fe40   4  935fedb 935ff39 935ff94 936017b
093603c0   1  936043e
09360630   1  93606b5
093608b0   3  936093a 9360998 93609f3
09360c60   2  9360d1e 9360d72
093630c0   1  936316b
093633c0   1  9363431
093635e0   1  9363664
093638f0   2  9363d8a 9364118
```

Per-site last definition of RDI/RSI for the four database callers (line
numbers are the `func_0x0135fe50()` lines of the GHIDRA decompiles, paired in
address order; the decompiler had no prototype, so the arguments come from the
disassembly):

```
B_host 0x2F90380 (15)
  0x2F905B2 L144  RDI<=mov rdi,r14        RSI<=mov rsi,r12
  0x2F90601 L150  RDI<=mov rdi,r14        RSI<=mov rsi,r12
  0x2F907E4 L220  RDI<=lea rdi,[rbx+0x90] RSI<=mov rsi,r12
  0x2F909E7 L288  RDI<=mov rdi,r15        RSI<=mov rsi,r12
  0x2F90BE4 L356  RDI<=lea rdi,[rbx+0x90] RSI<=mov rsi,r12
  0x2F90DDA L420  RDI<=lea rdi,[rbx+0x90] RSI<=mov rsi,r12
  0x2F90FDD L488  RDI<=mov rdi,r15        RSI<=mov rsi,r12
  0x2F91229 L556  RDI<=mov rdi,r14        RSI<=mov rsi,r12
  0x2F91278 L637  RDI<=mov rdi,r14        RSI<=mov rsi,r12
  0x2F9145B L643  RDI<=lea rdi,[rbx+0x90] RSI<=mov rsi,r12
  0x2F91654 L713  RDI<=lea rdi,[rbx+0x90] RSI<=mov rsi,r12
  0x2F9184D L781  RDI<=lea rdi,[rbx+0x90] RSI<=mov rsi,r12
  0x2F91A19 L849  RDI<=lea rdi,[rbx+0x90] RSI<=mov rsi,r12
  0x2F91C12 L917  RDI<=lea rdi,[rbx+0x90] RSI<=mov rsi,r12
  0x2F91E12 L985  RDI<=mov rdi,r15        RSI<=mov rsi,r12
C_host 0x2C6E940 (14)
  0x2C6EF96 L326  RDI<=lea rdi,[rbx+0x190] RSI<=mov rsi,r13
  0x2C6F049 L333  RDI<=lea rdi,[rbx+0x190] RSI<=mov rsi,r13
  0x2C6F241 L428  RDI<=lea rdi,[rbx+0x190] RSI<=lea rsi,[rbx+0x1c238]
  0x2C6F41C L470  RDI<=lea rdi,[rbx+0x190] RSI<=mov rsi,r13
  0x2C6F6BE L557  RDI<=mov rdi,r15        RSI<=mov rsi,r12
  0x2C6F70D L640  RDI<=mov rdi,r15        RSI<=mov rsi,r12
  0x2C6FA40 L712  RDI<=lea rdi,[rbx+0x190] RSI<=lea rsi,[rbx+0x1c238]
  0x2C6FAA9 L720  RDI<=lea rdi,[rbx+0x190] RSI<=lea rsi,[rbx+0x1c238]
  0x2C6FCFD L786  RDI<=lea rdi,[rbx+0x190] RSI<=lea rsi,[rbx+0x1c238]
  0x2C6FDAD L825  RDI<=lea rdi,[rbx+0x190] RSI<=lea rsi,[rbx+0x1c238]
  0x2C6FFAB L901  RDI<=lea rdi,[rbx+0x190] RSI<=lea rsi,[rbx+0x1c238]
  0x2C70238 L972  RDI<=mov rdi,r14        RSI<=mov rsi,r15
  0x2C7043E L1065 RDI<=mov rdi,r15        RSI<=mov rsi,r12
  0x2C7048D L1073 RDI<=mov rdi,r15        RSI<=mov rsi,r12
old_fb3c 0x93573A0 (3)
  0x935796A L307  RDI<=lea rdi,[rsp+0x160] RSI<=lea rsi,[rsp+0x178]
  0x9357C0A L583  RDI<=lea rdi,[rsp+0x160] RSI<=lea rsi,[rsp+0x178]
  0x9358566 L767  RDI<=lea rdi,[rsp+0x160] RSI<=lea rsi,[rsp+0x178]
grandparent 0x93515B0 (29)
  0x9352CA5 L937  RDI<=lea rdi,[rsp+0x2f0] RSI<=mov rsi,rbx
  0x9352CFF L956  RDI<=lea rdi,[rsp+0x300] RSI<=mov rsi,rbx
  0x9352D59 L975  RDI<=lea rdi,[rsp+0x310] RSI<=mov rsi,rbx
  0x9352DB3 L994  RDI<=lea rdi,[rsp+0x320] RSI<=mov rsi,rbx
  0x9352E0D L1013 RDI<=lea rdi,[rsp+0x330] RSI<=mov rsi,rbx
  0x9352E5C L1025 RDI<=lea rdi,[rsp+0x340] RSI<=mov rsi,rbx
  0x9352EB6 L1044 RDI<=lea rdi,[rsp+0x360] RSI<=mov rsi,rbx
  0x9352F10 L1063 RDI<=lea rdi,[rsp+0x350] RSI<=mov rsi,rbx
  0x9353691 L1331 RDI<=mov rdi,r15        RSI<=mov rsi,r14
  0x9353729 L1354 RDI<=mov rdi,r15        RSI<=mov rsi,r14
  0x9353798 L1371 RDI<=mov rdi,r15        RSI<=mov rsi,r14
  0x9353804 L1389 RDI<=mov rdi,r15        RSI<=mov rsi,r14
  0x9353B26 L1594 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
  0x9353BF1 L1803 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
  0x9353E68 L1895 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
  0x935443C L2028 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
  0x93544B2 L2049 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
  0x935479F L2182 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
  0x935480E L2200 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
  0x9354C7D L2336 RDI<=mov rdi,r12        RSI<=mov rsi,rbx
  0x9354CF1 L2359 RDI<=mov rdi,r12        RSI<=mov rsi,rbx
  0x935534D L2847 RDI<=mov rdi,r15        RSI<=mov rsi,r12
  0x93553B4 L2949 RDI<=mov rdi,r15        RSI<=mov rsi,r12
  0x935542B L3062 RDI<=mov rdi,r15        RSI<=mov rsi,r12
  0x93556EE L3086 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
  0x9355999 L3113 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
  0x93567D1 L3492 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
  0x9356A84 L3601 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
  0x9356EE4 L3837 RDI<=lea rdi,[rsp+0x470] RSI<=lea rsi,[rsp+0x2f0]
```

No site loads RDI/RSI directly from a global: RSI is always a stack/struct
pointer or a register move. No function that calls the packer references the
registry nodes `0xEBC54D0`/`0xEBC3288`; those are only written by static
constructors.

#### 0x41AA930 identity

A real 99-byte function (FDE `0x41AA930..0x41AA993`) with **no direct
callers**. Its whole body:

```
push rbp; mov rbp,rsp; push rbx; push rax
rbx = [0xAFDE498]; if (rbx) goto done
rdi = &0xAFDE498; rsi = 0x93660A0; call 0x296A720   ; allocate/register 0x80-byte object
[rbx+0x30]=0x259B6A0; [rbx+0x38]=0x48ADE80; [rbx+0x48]=0x93660B0; [rbx+0x78]|=0x10
call 0x41AA9A0; [0xAFDE417]=rax
done: rax=rbx; ret
```

It is one of a dependency chain `0x41AA930 -> 0x41AA9A0 -> 0x41AAA10 ->
0x41AAA80` (each initializes a singleton, then calls the previous one). Its
address is stored at `0xEBC54D0` by the static constructor `0x9365F80`, which
builds a global `{function, next}` callback list rooted at `0xEBC54E0`
(nodes `0xEBC54A0/4B0/4C0/4D0`, each `{func, next=previous}`). The helper
`0x296A720` reads `fs:[0]` (TLS), allocates 0x80 bytes and registers the
object in a global table at `[0xEBC42A8]+0x48`, so the family is a
thread-local/static lazy-initializer registry, not a data descriptor.
`0xEBC3288` (the RDI) is a node of another instance of the same registry,
built by constructor `0x9364420`: `0xEBC3288 = {0x42283C0, 0xEBC3278}`. So the
failing call passed (registry node, callback) - the packer's `(output,
descriptor)` signature does not fit it.

#### Decision tree for the next run

1. `desc_saved_mismatch` present -> entry bug: the implementation's
   descriptor is not the entry RSI. Fix the entry before interpreting more.
2. `ret` in `0x400000..0xEBC8000` and `ret-5` is one of the continuations
   above:
   * `ret-5` in B_host/C_host/grandparent/old_fb3c: compare the observed RSI
     with the last-def table. A stack/struct last-def with a code-pointer
     value means the register diverged -> caller-computed-pointer anomaly;
     reconcile with the no-crash-without-L4 runs by checking whether that
     site is only reached after the redirect changed earlier flow (e.g. a
     loop over the `0xEBC54E0` registry).
   * `ret-5` in any other function: same procedure, classify by that site's
     RDI/RSI last-def.
3. `ret` in the image but not in the table -> indirect call (none is
   statically referenced), return-address corruption, or a tail-jump/ABI
   mismatch. Check `[ret-5] == 0xE8` and use the four stack qwords.
4. `ret_off=external` -> the caller is outside the main executable (a PRX or
   generated/JIT code in the final RWE segment); the table does not apply.
   Identify the module from `ret` and treat it as a cross-module ABI
   mismatch.
5. `ret` maps to a site and RSI matches the table, yet the terminate persists
   -> the packer arguments are normal; look downstream (timing/state), not at
   this call.

No emulator build and no GPU/game run was performed for this section; the only
build is the standalone L4 test TU (which passes).

---

### 3.10 L4-RUNTIME5: force-fallback A/B and trampoline payload verification

**Run 0x70726f6823 evidence** (wave 23) narrowed the first in-game call to a
static-init list walker: the call is an indirect `call rax` at `0x400062` in
`app.elf`, the list root is `0xEBC54E0`, `RSI=0x41AA930` (the TLS/static-init
registry initializer of §3.9, not a descriptor) and `RDI=0xEBC3288`. The
native result is `0x8A6C0010`, so the entry falls back, the trampoline replays
the displaced entry bytes and the game then terminates with
`sceAgcDcbSetFlip: invalid command buffer cursors` (L4-unique: baseline runs
do not terminate there). The trampoline math is verified: `resume = entry + 6
= 0x175FE56`.

Three mechanisms are still mixed in that outcome and must be separated:

* (a) native implementation/dependency side effects (the packer ran, the
  dependency install read the type tables and installed adapters),
* (b) trampoline execution (the guest replay through the generated stub),
* (c) the mere redirect/import append (entry patch, new `JUMP_SLOT`, PLT
  growth, GOT relocation).

#### Force fallback (`KYTY_L4_FORCE_FALLBACK=1`)

Read once (`L4::ForceFallbackEnabled`). When set:

* `KytyL4EnsureDependencies` skips every dependency step: no type-table read,
  no guest-memory adapters, no `InstallGuestAbiDependencies`; the dependency
  struct stays zeroed (`gReady == false`) and the native packer cannot run.
  The trampoline is still discovered and published, because the forced
  fallback needs a valid jump target; it is not a dependency.
* `KytyL4DescriptorPackerImpl` runs the probe (if enabled) and then returns
  `{DescriptorErrorUnavailable, fallback=1}` immediately, without reading a
  descriptor field or packing. If no trampoline could be published the
  fallback flag is 0, so the entry keeps the fail-closed sentinel instead of
  jumping to null.
* The naked entry is unchanged: it restores the full entry state and jumps to
  the trampoline exactly as on a native error.

#### Trampoline audit log

At discovery the runtime prints once:

```
[kyty-l4] trampoline resume=0x175fe56 payload=4c06<displaced> page=<first 16 bytes>
```

`payload` is the preserved `'L',<length>,<6 displaced bytes>` the relinker
wrote after the function, `resume` is `entry + 6`, and `page` is the
executable stub itself (displaced bytes, `ff 25 00 00 00 00`, then the
absolute resume literal). This proves the generated stub contents at runtime
rather than by relinker-side reasoning only.

#### Entry/continuation bytes in the probe

`KYTY_L4_PROBE_DESC=1` now appends `entry6=<hex> cont6=<hex>`: the six bytes
at the redirected entry (expected `ff 25 ...`, the applied GOT jump) and the
six bytes at entry+6 (the first untouched guest instruction, the trampoline
resume target). The entry VA is published by the host module through
`SetRedirectedEntryAddress`; the probe reads it directly when no dependency
is installed, so the fields are present in force-fallback runs too. `unset`
means the host module did not publish the address.

#### Import-only control (`KYTY_L4_TEST_IMPORT_ONLY=1`)

The planner still appends the new `JUMP_SLOT` and renames it
(`AppendsImport`), but plans a zero-length entry patch (the description says
`[import-only: entry not patched]`). The pipeline applies the rename, grows
the PLT and writes no entry bytes; the redirect is still counted
(`applied=1`). With the entry unpatched the redirect itself never runs. It
requires `KYTY_L4_REDIRECT` to be on (the import only exists in a redirect
plan).

**Correction (L4-RUNTIME6):** the predicted signature "no native entry call"
is wrong. The run-C game log
(`logs/game-20261212-133926.log`) contains
`[kyty-l4] dependencies installed ... fallback=0x0` and
`native descriptor packer executed n=1 ... native_counter=1`, with the entry
verified at its original prologue `554889e54157` and no trampoline payload.
The native entry was reached through the appended GOT slot, which had been
placed on the `-1` terminator of the pointer walk (§3.11), not through the
entry patch. Run C therefore isolates neither (c) alone nor the entry patch;
it proves the GOT slot is the call path.

#### A/B/C decision matrix

| Run | Env | Isolates | Predicted signature | Interpretation |
|---|---|---|---|---|
| A | `KYTY_L4_FORCE_FALLBACK=1 KYTY_L4_PROBE_DESC=1` | (b)+(c), no (a) | `[kyty-l4] force fallback: dependencies skipped trampoline=0x...`, `trampoline resume=0x175fe56 ...`, `entry6=ff25... cont6=...`, no `native descriptor packer executed`, no `dependencies installed`, then fallback replay | terminate persists -> trampoline mechanics or import append cause it; clean -> native impl/deps side effects cause it |
| B | normal redirect (`KYTY_L4_REDIRECT=descriptor_packer`, probe on) | (a)+(b)+(c) | `dependencies installed`, `native descriptor packer executed ... result=0x8a6c0010`, `fallback reason=0x8a6c0010`, same replay | reproduces the L4-unique terminate; compare with A |
| C | `KYTY_L4_REDIRECT=descriptor_packer KYTY_L4_TEST_IMPORT_ONLY=1` (only if A terminates) | (c) alone | `L4 appended import: ...`, `L4 redirect: applied=1/1`, `[import-only: entry not patched]`, no native entry call, no probe entry line | terminate persists -> import append/PLT growth alone is the cause; clean -> the trampoline replay is the cause |

If A is clean, (a) is the cause and B is only the confirmation run. If A
terminates, C separates the trampoline from the import append. If C is clean
as well, the remaining suspect is the trampoline replay path (register state
or the resumed instruction), not the import.

#### Risks

* Force fallback still publishes the trampoline, so it does not test the
  "no trampoline" fail-closed path; that path stays covered by the sentinel
  rule in §3.5.
* The probe's direct read of the entry is safe because the entry is executing;
  it is not a general-purpose unchecked read.
* Import-only leaves the appended GOT slot and PLT entry in the image even
  though the entry is not patched. That is the point of the control, but the
  run is not a baseline-equivalent image; compare it only with the redirected
  run.
* A terminate in A can still be a downstream state effect of a *different*
  earlier call than the first one; the probe throttle and the fallback lines
  must be read together.

No emulator build and no GPU/game run was performed for this section; the
standalone L4 test TU is the only build.

---

### 3.11 L4-RUNTIME6: PLT/GOT aliasing audit and the real run-C call path

**Question.** Run C (`KYTY_L4_REDIRECT=descriptor_packer
KYTY_L4_TEST_IMPORT_ONLY=1`) left the entry at its original prologue and
published no trampoline, yet the game log reported
`[kyty-l4] dependencies installed ... fallback=0x0` and
`native descriptor packer executed n=1 ... native_counter=1`. Since
`KytyL4EnsureDependencies` and the native entry only run when
`KytyL4DescriptorPacker` is entered, something called the host entry. The
working hypothesis was that appending `JUMP_SLOT` 730 changed an existing PLT
stub so a call site now jumps to the new GOT slot. That hypothesis is
**refuted** at byte level; the real alias is a pointer-table terminator.

**Method.** Independent Python ELF reader over the program headers and
`PT_DYNAMIC` (the images carry no section headers), plus Capstone 5.0.7 for
the caller. Analysed images:

* baseline `/mnt/hdd/anykyty-runtime/2026-12-06-gta6/run/app.elf.pre-l4`
  (SHA-256 `a5881357…`),
* import-only `work/app.elf.c-test` and `run/app.elf` (the file the run
  actually executed, mtime 13:39, game start 13:39:26),
* redirect `work/app.elf.l4`.

#### PLT structure (byte level)

| property | baseline | import-only/redirect |
|---|---|---|
| `DT_PLTGOT` | `0xA7EA018` | `0xA7EA018` |
| `DT_JMPREL` | `0x10852798` | `0x108527B0` |
| `DT_PLTRELSZ` | `730*24` | `731*24` |
| PLT header | `0x93664E0` (`ff35`→`GOT+8`, `ff25`→`GOT+16`) | same |
| PLT stubs (16 B) | 730, `0x93664F0`…`0x9369280` | same |
| stub *i* target | `GOT+24+8*i` | same |
| last stub (729) target | `0xA7EB6F8` | `0xA7EB6F8` |
| stub-target mismatches | 0 | 0 |
| `.plt` bytes SHA-256 | `b2bd502d…` | `b2bd502d…` (identical) |

One stub is replaced by a direct jump (`stub[632]` at `0x9368C70`,
`e9 4d aa 1b f7` → `0x5236C2`; the relinker already reports it as a replaced
PLT stub). It has no GOT target in any image.

**Stub→GOT→import mapping, baseline vs import-only.** Every one of the 730
stubs that still jumps through the GOT resolves to `GOT+24+8*i` in both
images; no stub target changed and no stub was added. A census over all
executable segments (direct `E8`/`E9`, RIP-relative operands, literal
qwords, relocation offsets and addends) finds **no stub unreferenced**:
each stub is reached by at least one of those forms, so "repurpose an
unreferenced stub" is not available for this title. The appended
`JUMP_SLOT` 730 has **no PLT stub at all** (the PLT still ends at stub 729),
and **no stub targets it**.

#### The real alias: the GOT slot was a table terminator

The function at `0x400010` in `app.elf` is a csu-style registry walk
(`call rax` at `0x400041` forward, `0x400062` backward):

* forward: `rbx = 0xA7ED980`, end `[0xA7E9FB0] = 0xA7ED980` (relocated), empty;
* backward: `rbx = 0xA7ED960`, walk **down**, skip zero, stop at `-1`,
  otherwise `call rax`.

The first `-1` qword below `0xA7ED960` is exactly
`0xA7EB700 = highest_plt_got + 8`. In the baseline it is skipped as the
terminator. The appended `JUMP_SLOT` relocation wrote the native address
there, so the walk no longer terminated: it called the native entry from
`0x400062`. The return address is `0x400064`, matching the probe lines from
runs A/B (`ret=0x400064`). This also explains why `RSI=0x41AA930` (leftover
walker state) was never a descriptor, and why `entry6=ff25…` in those runs was
incidental: the call did not go through the entry patch.

**Verdict:** the call path was
`0x400045 walk → call rax (0x400062) → GOT 0xA7EB700 = native`.
There is no PLT-stub aliasing. The bug is that the slot search accepted a
sentinel (`0xff` fill) as "free".

#### Fix

`RelinkerPipeline.cpp` (L4 hook, `// L4-RUNTIME6`):

* reads the real PLT layout from `DT_PLTGOT`/`DT_PLTRELSZ` and records every
  stub's GOT target (replaced stubs have none);
* a candidate slot is refused when it is targeted by `RELA`/`JMPREL`/`RELR`,
  is a PLT stub target, holds anything but zero fill (a `-1`/`0xff`
  terminator is never free space), is referenced by a RIP-relative operand,
  or lies inside a `-1`-terminated pointer table (nearest sentinel above;
  everything between must be zero or a relocation target);
* when the adjacent slot is refused, it searches the containing writable
  `PT_LOAD` from its end downward, i.e. the zero-filled segment tail, which
  no declared table reaches;
* the planned entry patch is decoded back and must equal the chosen GOT
  address; in import-only mode the entry bytes must still equal the original;
* the new GOT must not be a PLT stub target.

`Redirect.cpp`: the new slot must be non-zero, 8-byte aligned, distinct from
every existing import GOT and not interleaved with the PLT GOT span.

#### Verification (relinker CLI, no emulator)

Three runs of the rebuilt relinker on `inputs/eboot.elf` with
`--sce-module-path inputs`:

| file | PLT stubs | stub-target mismatches | appended `rela[730]` | entry6 | payload `+424` |
|---|---|---|---|---|---|
| baseline | 730 | 0 | none | `554889e54157` (original) | `cc…` |
| import-only | 730 | 0 | `r_offset=0xA7EFFF8`, `4wEPd7vQqB0` | `554889e54157` (original) | `cc…` |
| redirect | 730 | 0 | `r_offset=0xA7EFFF8`, `4wEPd7vQqB0` | `ff25a2010909` → `0xA7EFFF8` | `4c06 554889e54157` |

* Baseline is byte-identical to `app.elf.pre-l4` (`a5881357…`).
* The `.plt` bytes are identical in all three outputs.
* `0xA7EB700` still holds `ffffffffffffffff` in all three outputs. The
  downward walk still stops there; the init walk end is still `0xA7ED980`.
* The new slot `0xA7EFFF8` is above the walk start `0xA7ED960` and above the
  sentinel `0xA7ED970`, so neither walk can reach it.
* References to `0xA7EFFF8`: baseline none; import-only only the
  `.rela.plt` `r_offset` literal; redirect the same plus the intended
  `ff25` displacement at `0x175FE52`. No RIP-relative operand, stub or other
  relocation targets it.

#### Risks

* The chosen slot is in the zero-filled tail of a writable `PT_LOAD`
  (`p_memsz` beyond `p_filesz`). It is guaranteed zero at load and is
  unreferenced by any operand, literal, stub or relocation we can see, but a
  pointer computed at runtime could still name it; that residual risk is
  smaller than the known terminator conflict and is the same class as the
  previous slot's "fill is padding" assumption.
* Appending a PLT symbol shifts later `dynsym` indices. The output was
  checked to be consistent: the in-place `.rela.dyn` entries use the shifted
  indices (`732…738` for the former `731…737`) and `DT_HASH.nchain` is 739.
* The entry patch is now the only path to the native entry in a normal run.
  Its first real in-game execution has not been observed yet and belongs to
  the main session.

No emulator build and no GPU/game run was performed for this section; only
the relinker was built and run, and the L4 standalone test TU passes.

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
  patch L4 descriptor_packer: 0x135fe50 -> GOT 0xa7eb500 (KytyL4DescriptorPacker) bytes=ff 25 aa b6 48 9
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
alignment skip, the range-check `(type, field2)` arguments and the four
class-mask groups, raw type-table lookup, the guest-ABI entry output bytes and
fail-closed sentinel, and counter snapshots/format. The same compile/run was
repeated for L4-RUNTIME (output unchanged).

---

## 5. Validation plan (for the build that follows)

1. **Static**: relink with `KYTY_L4_REDIRECT` unset and with
   `descriptor_packer` (append) or `descriptor_packer@<nid>` (repurpose);
   diff the produced ELF. For the append strategy expect one new `.dynsym`
   entry `4wEPd7vQqB0`, one new `R_X86_64_JUMP_SLOT` at the validated GOT slot
   and one 6-byte text patch at `0x175FE50` (`ff 25 <rel32>`); for the
   repurpose strategy expect the existing import's name to change instead.
   `--dry-run` must show the same plan, and the `L4 redirect: applied=1/1`
   line must appear. `nm -D` on the patched `libSceAgcDriver.prx` must show
   `4wEPd7vQqB0`. Remember the fixed-base output adds `0x400000` at runtime:
   the relinker plans at input `0x135FE50` and the runtime entry is
   `0x175FE50` (§2.1, §3.7).
2. **GDB, original VA**: the Linux executable is fixed at `0x400000` by
   default, so `0x175FE50` is the runtime VA. Concrete plan (run by main, not
   this workstream):

   ```
   set pagination off
   set breakpoint pending on
   break *0x175FE50
   commands
     silent
     printf "L4 guest entry rdi=%p rsi=%p\n", $rdi, $rsi
     set $out = $rdi
     set $desc = $rsi
     x/2i $pc
     stepi                     # now in jmp *GOT(%rip)
     x/i $pc
     set $slotaddr = ($pc + 6) + *(int*)($pc + 2)
     printf "GOT slot=%p -> %p\n", $slotaddr, *(void**)$slotaddr
     info symbol *(void**)$slotaddr
     stepi                     # now in KytyL4DescriptorPacker
     info symbol $pc
     printf "native entry rdi=%p rsi=%p (must equal guest)\n", $rdi, $rsi
     continue
   end
   continue
   ```

   Expected: the first hit is `0x175FE50`, the next instruction is
   `jmp qword ptr [rip+disp32]`, the GOT slot resolves to the native entry
   (GDB prints `KytyL4DescriptorPacker` from the pre-patch symtab or
   `4wEPd7vQqB0` from the patched dynsym), and `$rdi`/`$rsi` at the native
   entry equal the guest values (output and descriptor). After `finish` (or a breakpoint on
   the return) `$rax` must equal the guest result; for a successful pack the
   16 bytes at `$out` must match the guest packer's output.
   A breakpoint on the native symbol (`break KytyL4DescriptorPacker` after
   the PRX is loaded) must fire the same number of times as the
   `[kyty-l4] native descriptor packer executed n=…` lines and
   `native_counter=…` in them.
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
| guest memory dependencies removed | one per applied redirect (the guest range-check helper and guest canary reads are no longer executed) | `AddGuestMemoryDependenciesRemoved(applied)` |

Counters are atomics and are reported through `FormatCounts`, so an A/B run
can print them per process. They are unit counts, not byte counts; the
descriptor entry's "memory dependencies removed" is deliberately a
conservative count of one per redirect.

---

## 7. Risks

* **ABI**: SysV register mapping is proven from the disassembly, but the
  native entry must preserve the guest's callee-saved set and stack alignment.
  The entry is in `GuestAbi.cpp` (RDI/RSI, overlapped struct at
  `+0x0C/+0x14/+0x24`) and L4-RUNTIME compiles it into `libSceAgcDriver`. A
  Windows x64 host build needs a register trampoline because its C ABI
  passes arguments in RCX/RDX; the `ANYPS5_KYTY_DLL` build does not include
  the L4 sources.
* **Range-check semantics**: `NativeDescriptorRangeCheck` mirrors
  `0x1764420` from its disassembly (type/raw bounds and the four field2
  class masks). Remaining risk: the mask constants and group shifts are
  transcribed by hand; the differential run (§5.4) is the oracle. The guest
  also writes `(type, field2)` to a caller-local struct, which the packer
  discards, so skipping that write is not observable.
* **Type table**: the snapshot is read from live guest memory at the first
  redirected call. It assumes the game does not rewrite `0xA2C51A0` /
  `0xA2C5760` afterwards; a missing or unreadable table fails closed (never a
  made-up success) and is retried on the next call. A table changed after the
  snapshot would make the native lookup and range check stale together.
* **Import repurposing**: renaming a GOT slot changes every caller of that
  import, not just the target function. The planner requires every slot with
  that NID to be unused; the pipeline supplies `Unused` from the surviving
  reference list after the unused-NID filter. With filtering disabled nothing
  is unused, so L4 refuses instead of guessing.
* **Appended GOT slot**: the new `JUMP_SLOT` used to be placed in the 8-byte
  "linker fill" right after the last PLT GOT slot. L4-RUNTIME6 showed that
  this qword is the `-1` terminator of a csu-style pointer walk, so the loader
  write turned the walk into a call to the native entry (§3.11). The slot is
  now chosen from the zero-filled tail of the containing writable `PT_LOAD`:
  it must be zero fill, no `RELA`/`JMPREL`/`RELR` target, no PLT stub target,
  no RIP-relative reference and not inside a `-1`-terminated pointer table,
  and the planned entry jump is decoded back before it is accepted. The
  residual risk is a runtime-computed pointer to that padding; the checks are
  a strong guard, not a proof.
* **Lazy binding**: the entry jumps straight to the GOT slot, bypassing the
  PLT stub. With eager binding (the relinker default, `DT_FLAGS=DF_BIND_NOW`)
  the loader has already filled the slot. With `--lazy-binding` the slot can
  still point into the PLT resolver at first call, and if PLT compaction
  removed that stub it is `int3`; an appended slot has no PLT stub at all, so
  it stays at its fill value. Use eager binding with L4 until the hook can
  see the binding mode.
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

1. Main builds `libSceAgcDriver` and the relinker (no build was run in
   L4-RUNTIME); confirm `KytyL4DescriptorPacker` is exported as its NID in the
   patched PRX (`readelf -Ws`/`nm -D`) and that the relink with and without
   `KYTY_L4_REDIRECT` is byte-identical when unset.
2. Run the GDB and differential checks from §5 in the real game, watching for
   `[kyty-l4] dependencies installed` and `[kyty-l4] native descriptor packer
   executed`.
3. Add the entry-byte fingerprint from the private DB build identity.
4. Only then add a second target, and only after its contract has the same
   level of proof.
