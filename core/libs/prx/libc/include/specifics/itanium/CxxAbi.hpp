#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_ITANIUM_CXXABI_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_ITANIUM_CXXABI_HPP

#include <cxxabi.h>

#if defined(__EMSCRIPTEN__) || defined(_WIN32)
namespace __cxxabiv1 {
extern "C" int __cxa_thread_atexit(void (*)(void*), void*, void*) noexcept;
}
#endif

#ifdef _LIBCPPABI_VERSION
#include <typeinfo>

namespace __cxxabiv1 {
class __class_type_info : public std::type_info {
public:
    // Mirrors libstdc++'s __sub_kind values exactly (libsupc++/cxxabi.h:
    // __virtual_mask = 0x1, __public_mask = 0x2, __hwm_bit = 2): the guest
    // exception runtime only stores and compares these integers, so the
    // behavior is identical whatever host standard library is used.
    enum __sub_kind {
        __unknown = 0,
        __not_contained = 1,
        __contained_ambig = 2,
        __contained_virtual_mask = 0x1,
        __contained_public_mask = 0x2,
        __contained_mask = 0x4,
        __contained_private = 0x4,
        __contained_public = 0x6
    };
    struct __upcast_result;
    struct __dyncast_result;
};

class __si_class_type_info : public __class_type_info {
public:
    const __class_type_info* __base_type;
};

struct __base_class_type_info {
    const __class_type_info* __base_type;
    long __offset_flags;
};

class __vmi_class_type_info : public __class_type_info {
public:
    unsigned int __flags;
    unsigned int __base_count;
    __base_class_type_info __base_info[1];
};

class __pbase_type_info : public std::type_info {
public:
    unsigned int __flags;
    const std::type_info* __pointee;
};

class __pointer_type_info : public __pbase_type_info {};

class __function_type_info : public std::type_info {};

class __fundamental_type_info : public std::type_info {};

class __pointer_to_member_type_info : public __pbase_type_info {
public:
    const __class_type_info* __context;
};

#ifdef __APPLE__
extern "C" int __cxa_thread_atexit(void (*)(void*), void*, void*) noexcept;
#endif
}
#endif

#endif
