# System V variadic ABI on Windows hosts

AnyKyty guest code uses the AMD64 System V ABI even when the host is Windows.
That includes variadic functions: the guest passes integer arguments in
`rdi, rsi, rdx, rcx, r8, r9`, floating-point arguments in `xmm0..xmm7`, and
the rest on the stack. The Windows x64 ABI is different, so every guest
variadic entry point must be marked `APS5_VABI` (`__attribute__((sysv_abi))`
on Windows).

## Why the wrappers exist

Clang rejects `va_start` in a System V variadic function on PE/COFF:

```
error: functions with the 'sysv_abi' attribute cannot be variadic
```

The backend can lower SysV `va_start`/`va_arg` on PE/COFF, but the frontend
does not allow the source form. GCC's MinGW port provides
`__builtin_sysv_va_*`, so the GCC path keeps an ordinary variadic body.

Clang therefore builds every guest variadic function as a pair:

1. a naked assembly wrapper with the guest-visible name and `sysv_abi`, which
   captures the SysV register save area and stack arguments into a `VaList`;
2. a generated C-linkage body whose name is suffixed with `__aps5_body`,
   taking the same named arguments plus an explicit `VaList*`.

The wrapper is not written by hand. `APS5_SYSV_VA_WRAPPER(name, namedGp,
namedFp)` emits the assembly from the number of named integer and vector
arguments, so the offsets, register range and context register come from one
reviewed implementation. The body is marked `used` so LTO keeps it even though
the only reference is the wrapper's inline assembly; the project's Clang
ThinLTO path links the ABI test with the body present. A manual full `-flto`
link can elide the landing pad around a throwing wrapper and is not a verified
configuration.

The body never declares `...`. It consumes arguments through
`APS5_SYSV_VA_ARG`, so the frontend sees a normal non-variadic function.

## Source macros

`core/libs/prx/libc/include/general/VabiMacros.hpp` defines:

| Macro | Clang/MinGW Windows | GCC/MinGW and Linux |
| --- | --- | --- |
| `APS5_VA_BODY(name)` | `name##__aps5_body` | `name` |
| `APS5_SYSV_VA_WRAPPER(name, namedGp, namedFp)` | naked wrapper with the guest-visible name | not used |
| `APS5_VA_TAIL` | `, VaList* aps5_va_context` | `...` |
| `APS5_VA_BODY_INTRO` | `extern "C" [[gnu::used]]` | empty |
| `APS5_SYSV_VA_EXPLICIT` | `1` | `0` |
| `APS5_SYSV_VA_LIST` | `VaList*` | `va_list` |
| `APS5_SYSV_VA_START` | `(list) = aps5_va_context` | `va_start` |
| `APS5_SYSV_VA_ARG` | `aps5_sysv_va_arg<T>(list)` | `va_arg` |
| `APS5_SYSV_VA_COPY` | `*(dest) = *(src)` | `va_copy` |
| `APS5_SYSV_VA_END` | no-op | `va_end` |

A source function is written as:

```c++
#if APS5_SYSV_VA_EXPLICIT
int APS5_VABI example(const char* format, ...) __attribute__((naked)) {
    APS5_SYSV_VA_WRAPPER(example, 1, 0);
}
#endif
APS5_VA_BODY_INTRO int APS5_VABI APS5_VA_BODY(example)(const char* format APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
    const int value = APS5_SYSV_VA_ARG(args, int);
    APS5_SYSV_VA_END(args);
    return value;
}
```

## Register-save frame

The wrappers use a fixed 224-byte frame:

```
entry:  rsp % 16 == 8
push rbp                     ; rsp % 16 == 0
mov  rsp, rbp
sub  $224, rsp

rsp + 16..56    rdi, rsi, rdx, rcx, r8, r9        (48 bytes)
rsp + 64..176   xmm0..xmm7, 16 bytes each         (128 bytes)
rsp + 192       VaList:
                  +0   uint32_t gp_offset
                  +4   uint32_t fp_offset
                  +8   void*    overflow_arg_area
                  +16  void*    reg_save_area
```

Only the registers a `va_arg` can still read are stored. A named integer
argument advances `gp_offset`, so its register is not copied; the same holds for
named vector arguments and `fp_offset`. A function with no named vector
arguments still saves all eight XMM registers because any of them can carry a
variadic `double`. The fixed frame keeps the canonical offsets and the unwind
record independent of the number of named arguments.

`VaList` is packed and is 24 bytes (`core/libs/prx/libc/include/general/VaList.hpp`).

Initial values:

```text
gp_offset          = 8 * named_gp_arguments
fp_offset          = 48 + 16 * named_fp_arguments
overflow_arg_area  = rbp + 16
reg_save_area      = rsp + 16
```

The context pointer is passed to the body in the next available GP register
(`rdi` when there are no named GP arguments, `rsi` after one, and so on). If
all six GP registers are already consumed by named arguments, the wrapper
passes the context pointer in the first stack argument slot instead.

`APS5_SYSV_VA_WRAPPER` accepts at most six named integer registers and eight
named vector registers. A named argument already passed on the stack would
move the first variadic stack slot past `rbp + 16`; no current guest variadic
export has one, and the macro does not model it.

`.seh_proc`, `.seh_pushreg`, `.seh_setframe`, `.seh_stackalloc`, and
`.seh_endprologue` emit the Windows unwind metadata required for the naked
frame. Do not remove them: without `.pdata`/`.xdata` the wrapper cannot be
unwound through. The native test build uses the equivalent `.cfi_*` directives,
so the generated wrapper is also executed on Linux.

## Argument consumption

The shared C++ layer in `VabiMacros.hpp` classifies a requested type with
`Aps5SysvVaClassification<T>()` (`Integer`, `Vector` or `Memory`) and consumes
it with `aps5_sysv_va_arg<T>`. The generated wrappers use the same slot sizes,
register counts and base offsets as that reader. On Linux the regression test
copies a compiler-built `va_list` and compares `aps5_sysv_va_arg<T>` against the
compiler's own `va_arg` for integers, doubles and `long double`, so the shared
handler is checked against the native lowering rather than only against its own
wrapper.

`aps5_sysv_va_arg<T>` implements the SysV rules:

- `double`: read from `reg_save_area + fp_offset` while
  `fp_offset < 48 + 8*16`, advancing by 16; otherwise read 8 bytes from
  `overflow_arg_area`.
- `long double`: 16-byte aligned stack slot.
- Everything else of size <= 8: read from `reg_save_area + gp_offset` while
  `gp_offset < 48`, advancing by 8; otherwise read 8 bytes from the stack.
- Larger aggregates are not supported by the helper and are static-asserted.

This is deliberately type-directed. The caller's register assignment depends
on the declared type, so the body must request exactly the type the guest
passed.

## `va_copy` and reentrancy

`VaList` is a self-contained value: copying the structure is a complete copy
of the cursor state, because both pointer fields point into the wrapper's
stack frame. `APS5_SYSV_VA_COPY` copies the structure on the explicit path and
uses `va_copy` elsewhere. The stack frame remains alive for the duration of
the body, including nested calls.

There are no globals, TLS, allocations, or locks in the wrapper. Reentrant and
nested variadic calls therefore use independent frames. The differential test `guest_sysv_variadic_abi` covers:

- integer register and stack arguments,
- floating-point register and stack arguments,
- mixed integer/double arguments with both register classes exhausted,
- named integer counts from zero through six, including the stack context slot,
- named vector counts of zero, one, seven and eight,
- `long double` in the overflow area,
- `va_copy` from a partially consumed list,
- reentrant calls that consume the outer list after an inner variadic call,
- the shared reader checked against the compiler's `va_arg`,
- an exception thrown by a body unwinding through the generated wrapper into a
  caller in another translation unit.

Run it natively on Linux. The Windows build compiles and statically validates
the same source; it is not executed, including under any compatibility layer.

## Host variadic consumers

Never pass a guest `VaList*` to a UCRT `v*` function such as `vsnprintf` or
`vfprintf`. Windows `va_list` is a `char*`, not the SysV structure. Guest
formatting goes through the explicit formatter
(`LibcDetail::FormatWindows`) or through a host-side `va_list` built from the
guest arguments, never by reinterpret-casting `VaList`.
