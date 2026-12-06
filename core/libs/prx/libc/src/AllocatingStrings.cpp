#include "prx/libc/include/Api.hpp"
#include "prx/libc/include/ApplicationHeap.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/HostErrno.hpp"
#include "SceTypes.hpp"
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstring>
#include <memory>
#include <new>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
extern "C" _invalid_parameter_handler _set_thread_local_invalid_parameter_handler(_invalid_parameter_handler);
#else
#include <unistd.h>
#endif

namespace {
std::atomic<GuestWriteHook_nid_no_patch> g_guestWriteHook{nullptr};
}

extern "C" {

void LibcSetGuestWriteHook_nid_no_patch(GuestWriteHook_nid_no_patch hook) {
    g_guestWriteHook.store(hook, std::memory_order_release);
}

GuestWriteHook_nid_no_patch LibcGetGuestWriteHook_nid_no_patch() {
    return g_guestWriteHook.load(std::memory_order_acquire);
}

char* APS5_VABI strndup_nid_postfix(const char* source, std::size_t limit) {
    if (!source && limit != 0) { errno = 22; return nullptr; }
    std::size_t length = 0;
    while (length < limit && source[length] != '\0') ++length;
    try {
        auto* result = static_cast<char*>(ApplicationHeapAllocate_nid_no_patch(length + 1));
        if (!result) { errno = 12; return nullptr; }
        if (length > 0) { std::memcpy(result, source, length); }
        result[length] = '\0';
        return result;
    } catch (const std::bad_alloc&) {
        errno = 12;
        return nullptr;
    }
}

char* APS5_VABI strdup_nid_postfix(const char* source) {
    return strndup_nid_postfix(source, static_cast<std::size_t>(-1));
}

#if APS5_SYSV_VA_EXPLICIT
int APS5_VABI asprintf_nid_postfix(char** destination, const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc asprintf_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $16, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rdx\n\tcall asprintf_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO int APS5_VABI APS5_VA_BODY(asprintf_nid_postfix)(char** destination, const char* format APS5_VA_TAIL) {
#ifdef _WIN32
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
#else
    std::va_list args;
    va_start(args, format);
#endif
    const int result = vasprintf_nid_postfix(destination, format, reinterpret_cast<VaList*>(args));
#ifdef _WIN32
    APS5_SYSV_VA_END(args);
#else
    va_end(args);
#endif
    return result;
}

int APS5_VABI vdprintf_nid_postfix(int descriptor, const char* format, VaList* args) {
    if (descriptor > SHRT_MAX) {
        errno = 24;
        return -1;
    }
    if (descriptor < 0) {
        errno = 9;
        return -1;
    }
    const int savedCallerErrno = errno;
    char* text = nullptr;
    const int count = vasprintf_nid_postfix(&text, format, args);
    if (count < 0) return -1;
    std::unique_ptr<char, decltype(&ApplicationHeapFree_nid_no_patch)> owner(text, ApplicationHeapFree_nid_no_patch);
    std::size_t remaining = static_cast<std::size_t>(count);
    const char* ptr = text;
    int writeError = 0;
    while (remaining > 0) {
        std::int64_t written = 0;
        if (const auto hook = g_guestWriteHook.load(std::memory_order_acquire)) {
            written = hook(descriptor, ptr, remaining);
            if (written <= 0) {
                writeError = errno;
                break;
            }
        } else {
#ifdef _WIN32
            const auto ignore = +[](const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, std::uintptr_t) {};
            const auto previous = _set_thread_local_invalid_parameter_handler(ignore);
            written = ::_write(descriptor, ptr, static_cast<unsigned int>(remaining));
            const int nativeError = errno;
            _set_thread_local_invalid_parameter_handler(previous);
#else
            written = ::write(descriptor, ptr, remaining);
            const int nativeError = errno;
#endif
            if (written <= 0) {
                writeError = written < 0 ? GuestErrnoFromHost_nid_no_patch(nativeError) : nativeError;
                break;
            }
        }
        ptr += written;
        remaining -= static_cast<std::size_t>(written);
    }
    owner.reset();
    if (remaining > 0) {
        if (writeError != 0) errno = writeError;
        return -1;
    }
    errno = savedCallerErrno;
    return count;
}

#if APS5_SYSV_VA_EXPLICIT
int APS5_VABI dprintf_nid_postfix(int descriptor, const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc dprintf_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $16, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rdx\n\tcall dprintf_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO int APS5_VABI APS5_VA_BODY(dprintf_nid_postfix)(int descriptor, const char* format APS5_VA_TAIL) {
#ifdef _WIN32
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
#else
    std::va_list args;
    va_start(args, format);
#endif
    const int result = vdprintf_nid_postfix(descriptor, format, reinterpret_cast<VaList*>(args));
#ifdef _WIN32
    APS5_SYSV_VA_END(args);
#else
    va_end(args);
#endif
    return result;
}

}
