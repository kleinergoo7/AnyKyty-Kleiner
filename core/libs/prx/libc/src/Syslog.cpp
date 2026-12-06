#include "prx/libc/include/Api.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/general/VabiMacros.hpp"
#include "SceTypes.hpp"
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#ifdef _WIN32
#include "prx/libc/include/WindowsFormatting.hpp"
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {
constexpr int priorityMask = 0x07;
constexpr int facilityMask = 0x3f8;
constexpr int userFacility = 1 << 3;
constexpr int internalLogPriority = 3 | 0x02 | 0x20 | 0x01;
constexpr int logPid = 0x01;
int logMask = 0xff;
int logOptions = 0;
int logFacility = userFacility;
const char* logIdentity = nullptr;
const char* fallbackIdentity = nullptr;
const char* const* programName = nullptr;

std::mutex& OutputMutex() {
    static std::mutex mutex;
    return mutex;
}

void Emit(int priority, const std::string& message) {
    if (!logIdentity && !fallbackIdentity && programName) fallbackIdentity = *programName;
    const char* identity = logIdentity ? logIdentity : fallbackIdentity;
    std::fprintf(stderr, "[syslog:%d] ", priority);
    if (identity) std::fputs(identity, stderr);
    if (logOptions & logPid) {
#ifdef _WIN32
        std::fprintf(stderr, "[%d]", ::_getpid());
#else
        std::fprintf(stderr, "[%d]", static_cast<int>(::getpid()));
#endif
    }
    if (identity) std::fputs(": ", stderr);
    const std::size_t visibleLength = std::strlen(message.c_str());
    std::fwrite(message.data(), 1, visibleLength, stderr);
    if (visibleLength == 0 || message[visibleLength - 1] != '\n') std::fputc('\n', stderr);
    std::fflush(stderr);
}

std::string ExpandErrorText(const char* format, int error) {
    std::string expanded;
    for (const char* cursor = format; *cursor; ++cursor) {
        if (cursor[0] == '%' && cursor[1] == 'm') {
            char text[128];
            strerror_r_nid_postfix(error, text, sizeof(text));

            for (const char* character = text; *character; ++character) {
                expanded += *character;
                if (*character == '%') expanded += '%';
            }
            ++cursor;
        } else if (cursor[0] == '%' && cursor[1] == '%') {
            expanded += "%%";
            ++cursor;
        } else {
            expanded += *cursor;
        }
    }
    return expanded;
}

std::string Format(const char* format, VaList* args) {
#ifdef _WIN32
    std::string buffer;
    LibcDetail::FormatWindows(nullptr, 0, format, args, &buffer);
    return buffer;
#else
    const int size = vsnprintf_nid_postfix(nullptr, 0, format, args);
    if (size <= 0) return {};
    std::string buffer(static_cast<std::size_t>(size) + 1, '\0');
    vsnprintf_nid_postfix(buffer.data(), buffer.size(), format, args);

    buffer.resize(static_cast<std::size_t>(size));
    return buffer;
#endif
}
}

extern "C" {
void LibcRegisterProgramName_nid_no_patch(const char* const* name) {
    std::lock_guard lock(OutputMutex());
    programName = name;
    fallbackIdentity = nullptr;
}

void APS5_VABI openlog_nid_postfix(const char* identity, int options, int facility) {
    std::lock_guard lock(OutputMutex());
    if (identity) logIdentity = identity;
    logOptions = options;
    if (facility != 0 && (facility & ~facilityMask) == 0) logFacility = facility;
}

void APS5_VABI closelog_nid_postfix() {
    std::lock_guard lock(OutputMutex());
    logIdentity = nullptr;
    fallbackIdentity = nullptr;
}

int APS5_VABI setlogmask_nid_postfix(int mask) {
    std::lock_guard lock(OutputMutex());
    const int previous = logMask;
    if (mask != 0) logMask = mask;
    return previous;
}

void APS5_VABI vsyslog_nid_postfix(int priority, const char* format, VaList* args) {
    const int saved = *__error_nid_postfix();
    std::lock_guard lock(OutputMutex());
    if (priority & ~(priorityMask | facilityMask)) {
        if (logMask & (1 << (internalLogPriority & priorityMask))) {
            char complaint[64];
            std::snprintf(complaint, sizeof(complaint), "syslog: unknown facility/priority: %x", priority);
            Emit(internalLogPriority, complaint);
        }
        priority &= priorityMask | facilityMask;
    }
    if (logMask & (1 << (priority & priorityMask))) {
        if ((priority & facilityMask) == 0) priority |= logFacility;
        Emit(priority, format ? Format(ExpandErrorText(format, saved).c_str(), args) : std::string());
    }
    *__error_nid_postfix() = saved;
}

#if APS5_SYSV_VA_EXPLICIT
void APS5_VABI syslog_nid_postfix(int priority, const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc syslog_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $16, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rdx\n\tcall syslog_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO void APS5_VABI APS5_VA_BODY(syslog_nid_postfix)(int priority, const char* format APS5_VA_TAIL) {
#ifdef _WIN32
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
#else
    std::va_list args;
    va_start(args, format);
#endif
    vsyslog_nid_postfix(priority, format, reinterpret_cast<VaList*>(args));

#ifdef _WIN32
    APS5_SYSV_VA_END(args);
#else
    va_end(args);
#endif
}
}
