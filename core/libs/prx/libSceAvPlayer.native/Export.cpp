#include "prx/libSceAvPlayer.native/include/Api.hpp"
#include <cstdarg>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libSceAvPlayer/include/LogCallback.hpp"

extern "C" {

#if APS5_SYSV_VA_EXPLICIT
int APS5_VABI sceAvPlayerPrintf(const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc sceAvPlayerPrintf\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $8, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rsi\n\tcall sceAvPlayerPrintf__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO int APS5_VABI APS5_VA_BODY(sceAvPlayerPrintf)(const char* format APS5_VA_TAIL) {
    if (!format) return -1;
#ifdef _WIN32
    APS5_SYSV_VA_LIST arguments;
    APS5_SYSV_VA_START(arguments, format);
    const int result = SceAvPlayerWriteLog(format, reinterpret_cast<VaList*>(arguments));
    APS5_SYSV_VA_END(arguments);
#else
    std::va_list arguments;
    va_start(arguments, format);
    const int result = SceAvPlayerWriteLog(format, reinterpret_cast<VaList*>(arguments));
    va_end(arguments);
#endif
    return result;
}

int APS5_VABI sceAvPlayerVprintf(const char* format, VaList* arguments) {
    if (!format) return -1;
    return SceAvPlayerWriteLog(format, arguments);
}

}
