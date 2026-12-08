#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_GENERAL_GENERALMACROS_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_GENERAL_GENERALMACROS_HPP

#include "VaList.hpp"

#include <stdarg.h>

#ifdef _WIN32
#define APS5_VABI __attribute__((sysv_abi))
#elif defined(APS5_WASM_EXPORT_SCAN)
#define APS5_VABI APS5_VABI
#else
#define APS5_VABI
#endif

// Clang cannot lower va_start for a System V ABI variadic function on Windows:
// the frontend rejects it outright. The function body is therefore renamed to
// a C-linkage helper that takes the SysV argument context explicitly, and a
// naked assembly wrapper with the original name captures the guest register
// and stack arguments into that context. GCC's MinGW port implements the
// __builtin_sysv_va_* extension, so that path keeps a normal variadic body.
#if defined(__cplusplus) && defined(_WIN32) && defined(__clang__)
#define APS5_VA_BODY(name) name##__aps5_body
#define APS5_VA_TAIL , VaList* aps5_va_context
#define APS5_SYSV_VA_EXPLICIT 1
#define APS5_VA_BODY_INTRO extern "C" [[gnu::used]]
#else
#define APS5_VA_BODY(name) name
#define APS5_VA_TAIL ...
#define APS5_SYSV_VA_EXPLICIT 0
#define APS5_VA_BODY_INTRO
#endif

#define APS5_VA_GP_REGISTERS 6
#define APS5_VA_FP_REGISTERS 8
#define APS5_VA_GP_SLOT_BYTES 8
#define APS5_VA_FP_SLOT_BYTES 16
#define APS5_VA_FP_REGISTER_BASE 48
#define APS5_VA_REGISTER_SAVE_AREA 16
#define APS5_VA_OVERFLOW_AREA 16
#define APS5_VA_LIST_OFFSET 192
#define APS5_VA_GP_OFFSET_FIELD 192
#define APS5_VA_FP_OFFSET_FIELD 196
#define APS5_VA_OVERFLOW_FIELD 200
#define APS5_VA_REGISTER_SAVE_FIELD 208
#define APS5_VA_FRAME_BYTES 224

#define APS5_VA_JOIN(a, b) APS5_VA_JOIN_INNER(a, b)
#define APS5_VA_JOIN_INNER(a, b) a##b
#define APS5_VA_STRINGIFY(value) APS5_VA_STRINGIFY_INNER(value)
#define APS5_VA_STRINGIFY_INNER(value) #value

#define APS5_VA_GP_CAPTURE_0 "movq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\t"
#define APS5_VA_GP_CAPTURE_1 "movq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\t"
#define APS5_VA_GP_CAPTURE_2 "movq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\t"
#define APS5_VA_GP_CAPTURE_3 "movq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\t"
#define APS5_VA_GP_CAPTURE_4 "movq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\t"
#define APS5_VA_GP_CAPTURE_5 "movq %r9, 56(%rsp)\n\t"
#define APS5_VA_GP_CAPTURE_6 ""

#define APS5_VA_FP_CAPTURE_0 "movaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\t"
#define APS5_VA_FP_CAPTURE_1 "movaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\t"
#define APS5_VA_FP_CAPTURE_2 "movaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\t"
#define APS5_VA_FP_CAPTURE_3 "movaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\t"
#define APS5_VA_FP_CAPTURE_4 "movaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\t"
#define APS5_VA_FP_CAPTURE_5 "movaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\t"
#define APS5_VA_FP_CAPTURE_6 "movaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\t"
#define APS5_VA_FP_CAPTURE_7 "movaps %xmm7, 176(%rsp)\n\t"
#define APS5_VA_FP_CAPTURE_8 ""

#define APS5_VA_GP_CAPTURE(n) APS5_VA_JOIN(APS5_VA_GP_CAPTURE_, n)
#define APS5_VA_FP_CAPTURE(n) APS5_VA_JOIN(APS5_VA_FP_CAPTURE_, n)

#define APS5_VA_GP_OFFSET_0 "0"
#define APS5_VA_GP_OFFSET_1 "8"
#define APS5_VA_GP_OFFSET_2 "16"
#define APS5_VA_GP_OFFSET_3 "24"
#define APS5_VA_GP_OFFSET_4 "32"
#define APS5_VA_GP_OFFSET_5 "40"
#define APS5_VA_GP_OFFSET_6 "48"
#define APS5_VA_GP_OFFSET(n) APS5_VA_JOIN(APS5_VA_GP_OFFSET_, n)

#define APS5_VA_FP_OFFSET_0 "48"
#define APS5_VA_FP_OFFSET_1 "64"
#define APS5_VA_FP_OFFSET_2 "80"
#define APS5_VA_FP_OFFSET_3 "96"
#define APS5_VA_FP_OFFSET_4 "112"
#define APS5_VA_FP_OFFSET_5 "128"
#define APS5_VA_FP_OFFSET_6 "144"
#define APS5_VA_FP_OFFSET_7 "160"
#define APS5_VA_FP_OFFSET_8 "176"
#define APS5_VA_FP_OFFSET(n) APS5_VA_JOIN(APS5_VA_FP_OFFSET_, n)

#define APS5_VA_CONTEXT_0 "leaq " APS5_VA_STRINGIFY(APS5_VA_LIST_OFFSET) "(%rsp), %rdi\n\t"
#define APS5_VA_CONTEXT_1 "leaq " APS5_VA_STRINGIFY(APS5_VA_LIST_OFFSET) "(%rsp), %rsi\n\t"
#define APS5_VA_CONTEXT_2 "leaq " APS5_VA_STRINGIFY(APS5_VA_LIST_OFFSET) "(%rsp), %rdx\n\t"
#define APS5_VA_CONTEXT_3 "leaq " APS5_VA_STRINGIFY(APS5_VA_LIST_OFFSET) "(%rsp), %rcx\n\t"
#define APS5_VA_CONTEXT_4 "leaq " APS5_VA_STRINGIFY(APS5_VA_LIST_OFFSET) "(%rsp), %r8\n\t"
#define APS5_VA_CONTEXT_5 "leaq " APS5_VA_STRINGIFY(APS5_VA_LIST_OFFSET) "(%rsp), %r9\n\t"
#define APS5_VA_CONTEXT_6 "leaq " APS5_VA_STRINGIFY(APS5_VA_LIST_OFFSET) "(%rsp), %rax\n\tmovq %rax, 0(%rsp)\n\t"
#define APS5_VA_CONTEXT(n) APS5_VA_JOIN(APS5_VA_CONTEXT_, n)

#if defined(_WIN32)
#define APS5_VA_WRAPPER_PROLOGUE(name) ".seh_proc " #name "\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $" APS5_VA_STRINGIFY(APS5_VA_FRAME_BYTES) ", %rsp\n\t.seh_stackalloc " APS5_VA_STRINGIFY(APS5_VA_FRAME_BYTES) "\n\t.seh_endprologue\n\t"
#define APS5_VA_WRAPPER_EPILOGUE "leave\n\tret\n\t.seh_endproc"
#else
#define APS5_VA_WRAPPER_PROLOGUE(name) "pushq %rbp\n\t.cfi_def_cfa_offset 16\n\t.cfi_offset %rbp, -16\n\tmovq %rsp, %rbp\n\t.cfi_def_cfa_register %rbp\n\tsubq $" APS5_VA_STRINGIFY(APS5_VA_FRAME_BYTES) ", %rsp\n\t"
#define APS5_VA_WRAPPER_EPILOGUE "leave\n\t.cfi_def_cfa %rsp, 8\n\t.cfi_restore %rbp\n\tret"
#endif

#define APS5_SYSV_VA_WRAPPER_TEXT(name, namedGp, namedFp) \
    APS5_VA_WRAPPER_PROLOGUE(name) \
    APS5_VA_GP_CAPTURE(namedGp) \
    APS5_VA_FP_CAPTURE(namedFp) \
    "movl $" APS5_VA_GP_OFFSET(namedGp) ", " APS5_VA_STRINGIFY(APS5_VA_GP_OFFSET_FIELD) "(%rsp)\n\t" \
    "movl $" APS5_VA_FP_OFFSET(namedFp) ", " APS5_VA_STRINGIFY(APS5_VA_FP_OFFSET_FIELD) "(%rsp)\n\t" \
    "leaq " APS5_VA_STRINGIFY(APS5_VA_OVERFLOW_AREA) "(%rbp), %rax\n\tmovq %rax, " APS5_VA_STRINGIFY(APS5_VA_OVERFLOW_FIELD) "(%rsp)\n\t" \
    "leaq " APS5_VA_STRINGIFY(APS5_VA_REGISTER_SAVE_AREA) "(%rsp), %rax\n\tmovq %rax, " APS5_VA_STRINGIFY(APS5_VA_REGISTER_SAVE_FIELD) "(%rsp)\n\t" \
    APS5_VA_CONTEXT(namedGp) \
    "call " #name "__aps5_body\n\t" \
    APS5_VA_WRAPPER_EPILOGUE

#define APS5_SYSV_VA_WRAPPER(name, namedGp, namedFp) \
    __asm__ __volatile__(APS5_SYSV_VA_WRAPPER_TEXT(name, namedGp, namedFp))

#if defined(__cplusplus)

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

static_assert(offsetof(VaList, gp_offset) == APS5_VA_GP_OFFSET_FIELD - APS5_VA_LIST_OFFSET);
static_assert(offsetof(VaList, fp_offset) == APS5_VA_FP_OFFSET_FIELD - APS5_VA_LIST_OFFSET);
static_assert(offsetof(VaList, overflow_arg_area) == APS5_VA_OVERFLOW_FIELD - APS5_VA_LIST_OFFSET);
static_assert(offsetof(VaList, reg_save_area) == APS5_VA_REGISTER_SAVE_FIELD - APS5_VA_LIST_OFFSET);
static_assert(sizeof(VaList) == APS5_VA_REGISTER_SAVE_FIELD - APS5_VA_LIST_OFFSET + sizeof(void*));

enum class Aps5SysvVaClass {
    Integer,
    Vector,
    Memory
};

template<class T>
constexpr Aps5SysvVaClass Aps5SysvVaClassification() {
    using Value = std::remove_cv_t<std::remove_reference_t<T>>;
    static_assert(!std::is_reference_v<T>, "va_arg requires an object type");
    static_assert(!std::is_same_v<Value, float>,
                  "float is promoted to double in variable arguments");
    if constexpr (std::is_same_v<Value, long double>) {
        return Aps5SysvVaClass::Memory;
    } else if constexpr (std::is_same_v<Value, double>) {
        return Aps5SysvVaClass::Vector;
    } else if constexpr (std::is_same_v<Value, std::nullptr_t>) {
        return Aps5SysvVaClass::Integer;
    } else {
        static_assert(std::is_arithmetic_v<Value> || std::is_pointer_v<Value> || std::is_enum_v<Value>,
                      "the explicit SysV variadic path supports scalars, pointers and enums");
        static_assert(sizeof(Value) <= APS5_VA_GP_SLOT_BYTES,
                      "aggregates larger than eight bytes are passed on the stack");
        return Aps5SysvVaClass::Integer;
    }
}

inline constexpr std::uint32_t Aps5SysvVaGpLimit =
    APS5_VA_GP_REGISTERS * APS5_VA_GP_SLOT_BYTES;
inline constexpr std::uint32_t Aps5SysvVaFpLimit =
    APS5_VA_FP_REGISTER_BASE + APS5_VA_FP_REGISTERS * APS5_VA_FP_SLOT_BYTES;

template<class T>
T aps5_sysv_va_arg(VaList* list) {
    const void* address;
    if constexpr (Aps5SysvVaClassification<T>() == Aps5SysvVaClass::Vector) {
        if (list->fp_offset < Aps5SysvVaFpLimit) {
            address = static_cast<const char*>(list->reg_save_area) + list->fp_offset;
            list->fp_offset += APS5_VA_FP_SLOT_BYTES;
        } else {
            address = list->overflow_arg_area;
            list->overflow_arg_area = static_cast<char*>(list->overflow_arg_area) + APS5_VA_GP_SLOT_BYTES;
        }
    } else if constexpr (Aps5SysvVaClassification<T>() == Aps5SysvVaClass::Memory) {
        const auto aligned = (reinterpret_cast<std::uintptr_t>(list->overflow_arg_area) + 15) & ~std::uintptr_t(15);
        address = reinterpret_cast<const void*>(aligned);
        list->overflow_arg_area = reinterpret_cast<void*>(aligned + APS5_VA_FP_SLOT_BYTES);
    } else {
        if (list->gp_offset < Aps5SysvVaGpLimit) {
            address = static_cast<const char*>(list->reg_save_area) + list->gp_offset;
            list->gp_offset += APS5_VA_GP_SLOT_BYTES;
        } else {
            address = list->overflow_arg_area;
            list->overflow_arg_area = static_cast<char*>(list->overflow_arg_area) + APS5_VA_GP_SLOT_BYTES;
        }
    }
    T value;
    std::memcpy(&value, address, sizeof(value));
    return value;
}

#endif

#if defined(__cplusplus) && APS5_SYSV_VA_EXPLICIT

#define APS5_SYSV_VA_LIST VaList*
#define APS5_SYSV_VA_START(list, last) ((void)((list) = aps5_va_context))
#define APS5_SYSV_VA_END(list) ((void)0)
#define APS5_SYSV_VA_ARG(list, type) aps5_sysv_va_arg<type>(list)
#define APS5_SYSV_VA_COPY(dest, src) ((void)(*(dest) = *(src)))

#elif defined(_WIN32) && !defined(__clang__)

#define APS5_SYSV_VA_LIST __builtin_sysv_va_list
#define APS5_SYSV_VA_START(list, last) __builtin_sysv_va_start(list, last)
#define APS5_SYSV_VA_END(list) __builtin_sysv_va_end(list)
#define APS5_SYSV_VA_ARG(list, type) __builtin_va_arg(list, type)
#define APS5_SYSV_VA_COPY(dest, src) __builtin_sysv_va_copy(dest, src)

#else

#define APS5_SYSV_VA_LIST va_list
#define APS5_SYSV_VA_START(list, last) va_start(list, last)
#define APS5_SYSV_VA_END(list) va_end(list)
#define APS5_SYSV_VA_ARG(list, type) va_arg(list, type)
#define APS5_SYSV_VA_COPY(dest, src) va_copy(dest, src)

#endif

#endif
