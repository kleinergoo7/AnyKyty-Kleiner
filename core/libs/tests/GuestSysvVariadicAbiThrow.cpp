#include "prx/libc/include/general/VabiMacros.hpp"

#if defined(__clang__)

extern "C" void APS5_VABI Aps5AbiThrow(int first, ...);

extern "C" [[gnu::naked]] void APS5_VABI Aps5AbiThrow(int first, ...) {
    APS5_SYSV_VA_WRAPPER(Aps5AbiThrow, 1, 0);
}

extern "C" [[gnu::used]] void APS5_VABI Aps5AbiThrow__aps5_body(int first, VaList* context) {
    throw aps5_sysv_va_arg<int>(context) + first;
}

#endif
