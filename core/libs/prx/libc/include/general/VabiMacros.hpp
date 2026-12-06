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
#define APS5_VA_BODY_INTRO extern "C"
#else
#define APS5_VA_BODY(name) name
#define APS5_VA_TAIL ...
#define APS5_SYSV_VA_EXPLICIT 0
#define APS5_VA_BODY_INTRO
#endif

#if defined(__cplusplus) && APS5_SYSV_VA_EXPLICIT

#include <cstdint>
#include <cstring>
#include <type_traits>

// System V ABI variadic argument helpers for the explicit-context path.
template<class T>
T aps5_sysv_va_arg(VaList* list) {
    static_assert(std::is_arithmetic_v<T> || std::is_pointer_v<T> || std::is_enum_v<T>,
                  "the explicit SysV variadic path supports scalars, pointers and enums; "
                  "small aggregates need a dedicated reader with the correct register class");
    const void* address;
    if constexpr (std::is_same_v<T, double>) {
        if (list->fp_offset < 48 + 8 * 16) {
            address = static_cast<const char*>(list->reg_save_area) + list->fp_offset;
            list->fp_offset += 16;
        } else {
            address = list->overflow_arg_area;
            list->overflow_arg_area = static_cast<char*>(list->overflow_arg_area) + 8;
        }
    } else if constexpr (std::is_same_v<T, long double>) {
        const auto aligned = (reinterpret_cast<std::uintptr_t>(list->overflow_arg_area) + 15) & ~std::uintptr_t(15);
        address = reinterpret_cast<const void*>(aligned);
        list->overflow_arg_area = reinterpret_cast<void*>(aligned + 16);
    } else {
        static_assert(sizeof(T) <= 8, "aggregates larger than eight bytes are passed on the stack");
        if (list->gp_offset < 48) {
            address = static_cast<const char*>(list->reg_save_area) + list->gp_offset;
            list->gp_offset += 8;
        } else {
            address = list->overflow_arg_area;
            list->overflow_arg_area = static_cast<char*>(list->overflow_arg_area) + 8;
        }
    }
    T value;
    std::memcpy(&value, address, sizeof(value));
    return value;
}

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
