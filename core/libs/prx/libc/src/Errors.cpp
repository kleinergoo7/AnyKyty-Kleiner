#include "prx/libc/include/WindowsFormatting.hpp"
#include "prx/libc/include/Api.hpp"
#include "prx/libc/include/FileStream.hpp"
#include "prx/libc/include/general/VabiMacros.hpp"
#include "prx/libc/include/General.hpp"
#include <algorithm>
#include <cstdarg>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

// Guest FreeBSD errno numbering, not the host CRT's numbering.
extern "C" const char* const sys_errlist_nid_postfix[] = {
    "No error: 0", "Operation not permitted", "No such file or directory",
    "No such process", "Interrupted system call", "Input/output error",
    "Device not configured", "Argument list too long", "Exec format error",
    "Bad file descriptor", "No child processes", "Resource deadlock avoided",
    "Cannot allocate memory", "Permission denied", "Bad address",
    "Block device required", "Device busy", "File exists",
    "Cross-device link", "Operation not supported by device", "Not a directory",
    "Is a directory", "Invalid argument", "Too many open files in system",
    "Too many open files", "Inappropriate ioctl for device", "Text file busy",
    "File too large", "No space left on device", "Illegal seek",
    "Read-only filesystem", "Too many links", "Broken pipe",
    "Numerical argument out of domain", "Result too large", "Resource temporarily unavailable",
    "Operation now in progress", "Operation already in progress", "Socket operation on non-socket",
    "Destination address required", "Message too long", "Protocol wrong type for socket",
    "Protocol not available", "Protocol not supported", "Socket type not supported",
    "Operation not supported", "Protocol family not supported", "Address family not supported by protocol family",
    "Address already in use", "Can't assign requested address", "Network is down",
    "Network is unreachable", "Network dropped connection on reset", "Software caused connection abort",
    "Connection reset by peer", "No buffer space available", "Socket is already connected",
    "Socket is not connected", "Can't send after socket shutdown", "Too many references: can't splice",
    "Operation timed out", "Connection refused", "Too many levels of symbolic links",
    "File name too long", "Host is down", "No route to host",
    "Directory not empty", "Too many processes", "Too many users",
    "Disc quota exceeded", "Stale NFS file handle", "Too many levels of remote in path",
    "RPC struct is bad", "RPC version wrong", "RPC prog. not avail",
    "Program version wrong", "Bad procedure for program", "No locks available",
    "Function not implemented", "Inappropriate file type or format", "Authentication error",
    "Need authenticator", "Identifier removed", "No message of desired type",
    "Value too large to be stored in data type", "Operation canceled", "Illegal byte sequence",
    "Attribute not found", "Programming error", "Bad message",
    "Multihop attempted", "Link has been severed", "Protocol error",
    "Capabilities insufficient", "Not permitted in capability mode", "State not recoverable",
    "Previous owner died"
};
static_assert(sizeof(sys_errlist_nid_postfix) / sizeof(sys_errlist_nid_postfix[0]) == 97);
extern "C" const int sys_nerr_nid_postfix = 97;

namespace {
bool NamedByStrerror(int error) { return error > 0 && error < 95; }

constexpr struct {
    int error;
    const char* text;
} extendedMessages[] = {
    {107, "State not recoverable"}, {108, "Owner dead"}, {152, "File positioning error"},
    {1040, "No message available"}, {1050, "No stream resources"}, {1051, "Not a stream"},
    {1062, "Other"}, {1074, "Stream timeout"},
};

const char* ExtendedMessage(int error) {
    for (const auto& entry : extendedMessages)
        if (entry.error == error) return entry.text;
    return nullptr;
}

void Describe(int error, char (&text)[128]) {
    if (const char* fixed = StrerrorText_nid_no_patch(error)) std::snprintf(text, sizeof(text), "%s", fixed);
    else std::snprintf(text, sizeof(text), "error_code=0x%08x", static_cast<unsigned>(error));
}
}

extern "C" {
const char* APS5_VABI StrerrorText_nid_no_patch(int error) {
    if (error == 0) return "No error";
    if (NamedByStrerror(error)) return sys_errlist_nid_postfix[error];
    return ExtendedMessage(error);
}

char* APS5_VABI strerror_nid_postfix(int error) {
    thread_local char buffer[128];
    Describe(error, buffer);
    return buffer;
}

int APS5_VABI strerror_r_nid_postfix(int error, char* buffer, std::size_t length) {
    if (length < 23) return 34;
    if (!buffer) throw std::invalid_argument("strerror_r: a null buffer of 23 bytes or more, which the console writes through");
    const int saved = *__error_nid_postfix();
    char text[128];
    Describe(error, text);
    *__error_nid_postfix() = saved;
    const std::size_t used = std::min(std::strlen(text), length - 1);
    bool written = GuestCopyOut_nid_no_patch(buffer, text, used);
    constexpr char zeros[256] = {};
    for (std::size_t offset = used; written && offset < length; offset += sizeof(zeros)) {
        written = GuestCopyOut_nid_no_patch(buffer + offset, zeros, std::min(sizeof(zeros), length - offset));
    }
    if (!written) throw std::invalid_argument("strerror_r: an unwritable buffer, which the console writes through");
    return 0;
}

void APS5_VABI perror_nid_postfix(const char* prefix) {
    if (!_Stderr_nid_postfix.IsOpen()) return;
    const int saved = *__error_nid_postfix();
    char message[128];
    strerror_r_nid_postfix(saved, message, sizeof(message));
    _Stderr_nid_postfix.Orientation(-1);
    auto* stream = GetNativeStream(&_Stderr_nid_postfix);
    std::string copied;
    if (prefix && CopyGuestString_nid_no_patch(prefix, 65536, copied) == 0 && !copied.empty()) std::fprintf(stream, "%s: %s\n", copied.c_str(), message);
    else std::fprintf(stream, "%s\n", message);
    *__error_nid_postfix() = saved;
}

#if APS5_SYSV_VA_EXPLICIT
[[noreturn]] void APS5_VABI _ZNSt3__122__libcpp_verbose_abortEPKcz_nid_postfix(const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc _ZNSt3__122__libcpp_verbose_abortEPKcz_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $8, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rsi\n\tcall _ZNSt3__122__libcpp_verbose_abortEPKcz_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO [[noreturn]] void APS5_VABI APS5_VA_BODY(_ZNSt3__122__libcpp_verbose_abortEPKcz_nid_postfix)(const char* format APS5_VA_TAIL) {
#ifdef _WIN32
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
#else
    std::va_list args;
    va_start(args, format);
#endif
    vfprintf_nid_postfix(&_Stderr_nid_postfix, format, reinterpret_cast<VaList*>(args));
#ifdef _WIN32
    APS5_SYSV_VA_END(args);
#else
    va_end(args);
#endif
    fflush_nid_postfix(&_Stderr_nid_postfix);
    std::abort();
}
}
