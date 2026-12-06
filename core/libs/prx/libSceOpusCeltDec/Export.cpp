#include "prx/libSceOpusCeltDec/include/Api.hpp"
#include "prx/libc/include/general/VabiMacros.hpp"
#include "prx/libSceOpusDec/include/OpusDecoder.hpp"
#include "prx/libSceOpusDec/include/OpusDecodeVariants.hpp"
#include <cstdarg>
#include <cstdint>
#include "prx/libc/include/General.hpp"

namespace {

OpusDecoderLibrary library("OpusCeltDec", true);

constexpr std::uint32_t ErrorBase = 0x81400000u;

} // namespace

extern "C" {

int APS5_VABI sceOpusCeltDecInitialize(std::uint32_t* context) { return library.Initialize(context); }

int APS5_VABI sceOpusCeltDecTerminate(const std::uint32_t* context) { return library.Terminate(context); }

int APS5_VABI sceOpusCeltDecGetSize(int channels) { return library.GetSize(channels); }

int APS5_VABI sceOpusCeltDecCreateEx(const std::uint32_t* context, void* state, int sampleRate, int channels) {
    return library.CreateEx(context, state, sampleRate, channels);
}

int APS5_VABI sceOpusCeltDecDecode(void* state, const std::uint8_t* data, int bytes, std::int16_t* pcm, int capacity) {
    return library.Decode(state, data, bytes, pcm, capacity);
}

int APS5_VABI sceOpusCeltDecDestroy(void* state) { return library.Destroy(state); }

int APS5_VABI sceOpusCeltDecCreate() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

#if APS5_SYSV_VA_EXPLICIT
int APS5_VABI sceOpusCeltDecCtl(void* state, int request, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc sceOpusCeltDecCtl\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $16, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rdx\n\tcall sceOpusCeltDecCtl__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO int APS5_VABI APS5_VA_BODY(sceOpusCeltDecCtl)(void* state, int request APS5_VA_TAIL) {
#ifdef _WIN32
    APS5_SYSV_VA_LIST list;
    APS5_SYSV_VA_START(list, request);
    const auto arguments = OpusDecoderLibrary::ReadCtlArguments(request, [&] { return APS5_SYSV_VA_ARG(list, int); }, [&] { return APS5_SYSV_VA_ARG(list, std::int32_t*); });
    APS5_SYSV_VA_END(list);
#else
    std::va_list list;
    va_start(list, request);
    const auto arguments = OpusDecoderLibrary::ReadCtlArguments(request, [&] { return APS5_SYSV_VA_ARG(list, int); }, [&] { return APS5_SYSV_VA_ARG(list, std::int32_t*); });
    va_end(list);
#endif
    return library.Ctl(state, request, arguments);
}

int APS5_VABI sceOpusCeltDecDecodeFloat(void* state, const std::uint8_t* data, int bytes, float* pcm, int capacity) {
    return OpusDecodeVariant(library, ErrorBase, state, data, bytes, pcm, capacity, OpusDefaultDecodePriority, true);
}

int APS5_VABI sceOpusCeltDecDecodeFloatWithPriority(void* state, const std::uint8_t* data, int bytes, float* pcm, int capacity, int priority) {
    return OpusDecodeVariant(library, ErrorBase, state, data, bytes, pcm, capacity, priority, true);
}

int APS5_VABI sceOpusCeltDecDecodeWithPriority(void* state, const std::uint8_t* data, int bytes, std::int16_t* pcm, int capacity, int priority) {
    return OpusDecodeVariant(library, ErrorBase, state, data, bytes, pcm, capacity, priority, false);
}

}
