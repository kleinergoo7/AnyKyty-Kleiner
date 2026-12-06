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

The body never declares `...`. It consumes arguments through
`APS5_SYSV_VA_ARG`, so the frontend sees a normal non-variadic function.

## Source macros

`core/libs/prx/libc/include/general/VabiMacros.hpp` defines:

| Macro | Clang/MinGW Windows | GCC/MinGW and Linux |
| --- | --- | --- |
| `APS5_VA_BODY(name)` | `name##__aps5_body` | `name` |
| `APS5_VA_TAIL` | `, VaList* aps5_va_context` | `...` |
| `APS5_VA_BODY_INTRO` | `extern "C"` | empty |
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
    __asm__ __volatile__(/* register capture, call example__aps5_body */);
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

The wrappers use a fixed frame:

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

`.seh_proc`, `.seh_pushreg`, `.seh_setframe`, `.seh_stackalloc`, and
`.seh_endprologue` emit the Windows unwind metadata required for the naked
frame. Do not remove them: without `.pdata`/`.xdata` the wrapper cannot be
unwound through.

## Argument consumption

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
nested variadic calls therefore use independent frames. The differential test
`guest_sysv_variadic_abi` covers:

- integer register and stack arguments,
- floating-point register and stack arguments,
- mixed integer/double arguments with both register classes exhausted,
- `va_copy` from a partially consumed list,
- reentrant calls that consume the outer list after an inner variadic call.

Run it in both the Linux and Windows builds. Compiling is not sufficient: the
register/stack cursor behavior must be executed.

## Host variadic consumers

Never pass a guest `VaList*` to a UCRT `v*` function such as `vsnprintf` or
`vfprintf`. Windows `va_list` is a `char*`, not the SysV structure. Guest
formatting goes through the explicit formatter
(`LibcDetail::FormatWindows`) or through a host-side `va_list` built from the
guest arguments, never by reinterpret-casting `VaList`.
