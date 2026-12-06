#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_GENERAL_VALIST_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_GENERAL_VALIST_HPP

#include <stdint.h>

// System V AMD64 argument list layout. The PS5 guest ABI uses the System V
// convention even when the host is Windows, so the guest-visible va_list is
// this structure rather than the Win64 char* form.
#pragma pack(push, 1)
struct VaList {
    uint32_t gp_offset;
    uint32_t fp_offset;
    void* overflow_arg_area;
    void* reg_save_area;
};
#pragma pack(pop)

#endif
