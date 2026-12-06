#include "prx/libc/include/Api.hpp"
#include "prx/libc/include/CodecvtUtf.hpp"
#include "prx/libSceLibcInternal/include/Api.hpp"
#include "prx/libSceLibcInternal/include/ErrExports.hpp"
#include "prx/libc/include/FileStream.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include "prx/libc/include/general/VabiMacros.hpp"
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include <cstdarg>

extern "C" {
extern const char* __progname_nid_postfix;

}

namespace {

FileStream* g_errFile = nullptr;
ErrExit g_errExit = nullptr;

FileStream* ErrFile() {
    if (g_errFile == nullptr) g_errFile = &_Stderr_nid_postfix;
    return g_errFile;
}

const char* ProgramName() {
    return __progname_nid_postfix ? __progname_nid_postfix : "(null)";
}

void Report(const char* format, VaList* args, const int* code) {
    FileStream* const stream = ErrFile();
    fprintf_nid_postfix(stream, "%s: ", ProgramName());

    if (format != nullptr) {
        vfprintf_nid_postfix(stream, format, args);

        if (code != nullptr) fputs_nid_postfix(": ", stream);
    }
    if (code != nullptr) fprintf_nid_postfix(stream, "%s\n", strerror_nid_postfix(*code));
    else fputs_nid_postfix("\n", stream);
}

[[noreturn]] void Exit(int status) {
    if (g_errExit != nullptr) g_errExit(status);
    LibcExit_nid_no_patch(status);
}

}

// System V ABI variadic arguments use the shared APS5_SYSV_VA_* macros from
// VabiMacros.hpp (included above).

extern "C" {

int* APS5_VABI _Geterrno_nid_postfix() {
    return __error_nid_postfix();
}

void APS5_VABI err_set_file_nid_postfix(FileStream* stream) {
    g_errFile = stream != nullptr ? stream : &_Stderr_nid_postfix;
}

void APS5_VABI err_set_exit_nid_postfix(ErrExit function) {
    g_errExit = function;
}

void APS5_VABI vwarnc_nid_postfix(int code, const char* format, VaList* args) {
    Report(format, args, &code);
}

void APS5_VABI vwarn_nid_postfix(const char* format, VaList* args) {
    vwarnc_nid_postfix(*__error_nid_postfix(), format, args);

}

void APS5_VABI vwarnx_nid_postfix(const char* format, VaList* args) {
    Report(format, args, nullptr);
}

[[noreturn]] void APS5_VABI verrc_nid_postfix(int status, int code, const char* format, VaList* args) {
    Report(format, args, &code);
    Exit(status);
}

[[noreturn]] void APS5_VABI verr_nid_postfix(int status, const char* format, VaList* args) {
    verrc_nid_postfix(status, *__error_nid_postfix(), format, args);

}

[[noreturn]] void APS5_VABI verrx_nid_postfix(int status, const char* format, VaList* args) {
    Report(format, args, nullptr);
    Exit(status);
}

#if APS5_SYSV_VA_EXPLICIT
void APS5_VABI warnc_nid_postfix(int code, const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc warnc_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $16, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rdx\n\tcall warnc_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO void APS5_VABI APS5_VA_BODY(warnc_nid_postfix)(int code, const char* format APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
    vwarnc_nid_postfix(code, format, reinterpret_cast<VaList*>(args));

    APS5_SYSV_VA_END(args);
}

#if APS5_SYSV_VA_EXPLICIT
void APS5_VABI warn_nid_postfix(const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc warn_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $8, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rsi\n\tcall warn_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO void APS5_VABI APS5_VA_BODY(warn_nid_postfix)(const char* format APS5_VA_TAIL) {
    const int code = *__error_nid_postfix();
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
    vwarnc_nid_postfix(code, format, reinterpret_cast<VaList*>(args));

    APS5_SYSV_VA_END(args);
}

#if APS5_SYSV_VA_EXPLICIT
void APS5_VABI _warn_nid_postfix(const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc _warn_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $8, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rsi\n\tcall _warn_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO void APS5_VABI APS5_VA_BODY(_warn_nid_postfix)(const char* format APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
    vwarn_nid_postfix(format, reinterpret_cast<VaList*>(args));

    APS5_SYSV_VA_END(args);
}

#if APS5_SYSV_VA_EXPLICIT
void APS5_VABI warnx_nid_postfix(const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc warnx_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $8, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rsi\n\tcall warnx_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO void APS5_VABI APS5_VA_BODY(warnx_nid_postfix)(const char* format APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
    vwarnx_nid_postfix(format, reinterpret_cast<VaList*>(args));

    APS5_SYSV_VA_END(args);
}

#if APS5_SYSV_VA_EXPLICIT
[[noreturn]] void APS5_VABI errc_nid_postfix(int status, int code, const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc errc_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $24, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rcx\n\tcall errc_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO [[noreturn]] void APS5_VABI APS5_VA_BODY(errc_nid_postfix)(int status, int code, const char* format APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
    verrc_nid_postfix(status, code, format, reinterpret_cast<VaList*>(args));

}

#if APS5_SYSV_VA_EXPLICIT
[[noreturn]] void APS5_VABI err_nid_postfix(int status, const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc err_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $16, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rdx\n\tcall err_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO [[noreturn]] void APS5_VABI APS5_VA_BODY(err_nid_postfix)(int status, const char* format APS5_VA_TAIL) {
    const int code = *__error_nid_postfix();
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
    verrc_nid_postfix(status, code, format, reinterpret_cast<VaList*>(args));

}

#if APS5_SYSV_VA_EXPLICIT
[[noreturn]] void APS5_VABI _err_nid_postfix(int status, const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc _err_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $16, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rdx\n\tcall _err_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO [[noreturn]] void APS5_VABI APS5_VA_BODY(_err_nid_postfix)(int status, const char* format APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
    verr_nid_postfix(status, format, reinterpret_cast<VaList*>(args));

}

#if APS5_SYSV_VA_EXPLICIT
[[noreturn]] void APS5_VABI errx_nid_postfix(int status, const char* format, ...) __attribute__((naked)) {
    __asm__ __volatile__(
        ".seh_proc errx_nid_postfix\n\tpushq %rbp\n\t.seh_pushreg %rbp\n\tmovq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\tsubq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\tmovq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\tmovq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\tmovaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\tmovaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\tmovaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\tmovaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\tmovl $16, 192(%rsp)\n\tmovl $48, 196(%rsp)\n\tleaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\tleaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\tleaq 192(%rsp), %rdx\n\tcall errx_nid_postfix__aps5_body\n\tleave\n\tret\n\t.seh_endproc");
}
#endif
APS5_VA_BODY_INTRO [[noreturn]] void APS5_VABI APS5_VA_BODY(errx_nid_postfix)(int status, const char* format APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, format);
    verrx_nid_postfix(status, format, reinterpret_cast<VaList*>(args));

}

}

extern "C" {
int APS5_VABI _ZNKSt7_MpunctIcE16do_negative_signEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7_MpunctIcE16do_positive_signEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7_MpunctIcE16do_thousands_sepEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7_MpunctIwE11do_groupingEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7_MpunctIwE13do_neg_formatEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7_MpunctIwE13do_pos_formatEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7_MpunctIwE14do_curr_symbolEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7_MpunctIwE14do_frac_digitsEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7_MpunctIwE16do_decimal_pointEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7_MpunctIwE16do_negative_signEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7_MpunctIwE16do_positive_signEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7_MpunctIwE16do_thousands_sepEv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

bool APS5_VABI sceLibcInternalPending3_016_nid_no_patch(const void* self) {
    (void)self;
    return false;
}
APS5_EXPORT("NQ81EZ7CL6w", sceLibcInternalPending3_016_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_017_nid_no_patch(const void* self, void* state, const char* first1, const char* last1, const char** mid1, char32_t* first2, char32_t* last2, char32_t** mid2) {
    return CodecvtUtf32In_nid_no_patch(self, state, first1, last1, mid1, first2, last2, mid2);
}
APS5_EXPORT("PJ2UDX9Tvwg", sceLibcInternalPending3_017_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_018_nid_no_patch(const void* self, void* state, const char32_t* first1, const char32_t* last1, const char32_t** mid1, char* first2, char* last2, char** mid2) {
    return CodecvtUtf32Out_nid_no_patch(self, state, first1, last1, mid1, first2, last2, mid2);
}
APS5_EXPORT("eoW60zcLT8Q", sceLibcInternalPending3_018_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_019_nid_no_patch(const void* self, void* state, const char* first, const char* last, std::size_t count) {
    return CodecvtUtf32Length_nid_no_patch(self, state, first, last, count);
}
APS5_EXPORT("m6rjfL4aMcA", sceLibcInternalPending3_019_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_021_nid_no_patch(const void* self) {
    (void)self;
    return 0;
}
APS5_EXPORT("Mo6K-pUyNhI", sceLibcInternalPending3_021_nid_no_patch);

bool APS5_VABI sceLibcInternalPending3_023_nid_no_patch(const void* self) {
    (void)self;
    return false;
}
APS5_EXPORT("9Vyfb-I-9xw", sceLibcInternalPending3_023_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_024_nid_no_patch(const void* self, void* state, const char* first1, const char* last1, const char** mid1, char16_t* first2, char16_t* last2, char16_t** mid2) {
    return CodecvtUtf16In_nid_no_patch(self, state, first1, last1, mid1, first2, last2, mid2);
}
APS5_EXPORT("+uPwCGfmJHs", sceLibcInternalPending3_024_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_025_nid_no_patch(const void* self, void* state, const char16_t* first1, const char16_t* last1, const char16_t** mid1, char* first2, char* last2, char** mid2) {
    return CodecvtUtf16Out_nid_no_patch(self, state, first1, last1, mid1, first2, last2, mid2);
}
APS5_EXPORT("0FKwlv9iH1c", sceLibcInternalPending3_025_nid_no_patch);

int APS5_VABI _ZNKSt7codecvtIDsc9_MbstatetE9do_lengthERS0_PKcS4_m_nid_postfix(const void* self, void* state, const char* first, const char* last, std::size_t count) {
    return CodecvtUtf16Length_nid_no_patch(self, state, first, last, count);
}

int APS5_VABI sceLibcInternalPending3_036_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("oDtGxrzLXMU", sceLibcInternalPending3_036_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_037_nid_no_patch(const void* self) {
    (void)self;
    return 0;
}
APS5_EXPORT("4fPIrH+z+E4", sceLibcInternalPending3_037_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_038_nid_no_patch(const void* self) {
    (void)self;
    return 6;
}
APS5_EXPORT("5BQIjX7Y5YU", sceLibcInternalPending3_038_nid_no_patch);

bool APS5_VABI sceLibcInternalPending3_039_nid_no_patch(const void* self) {
    (void)self;
    return false;
}
APS5_EXPORT("KheIhkaSrlA", sceLibcInternalPending3_039_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_040_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("WAPkmrXx2o8", sceLibcInternalPending3_040_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_041_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("ABFE75lbcDc", sceLibcInternalPending3_041_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_042_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("G1zcPUEvY7U", sceLibcInternalPending3_042_nid_no_patch);


int APS5_VABI sceLibcInternalPending3_066_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("VKdXFE7ualw", sceLibcInternalPending3_066_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_067_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("SmtBNDda5qU", sceLibcInternalPending3_067_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_078_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("G9LB1YD5-xc", sceLibcInternalPending3_078_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_079_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("J-0I2PtiZc4", sceLibcInternalPending3_079_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_091_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("BNZq-mRvDS8", sceLibcInternalPending3_091_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_092_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("wEU8oFtBXT8", sceLibcInternalPending3_092_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_103_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("GGqIV4cjzzI", sceLibcInternalPending3_103_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_104_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("bZ0oEGQUKO8", sceLibcInternalPending3_104_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_113_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("k8zgjeBmpVY", sceLibcInternalPending3_113_nid_no_patch);

int APS5_VABI sceLibcInternalPending3_114_nid_no_patch() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
APS5_EXPORT("tCihLs4UJxQ", sceLibcInternalPending3_114_nid_no_patch);

int APS5_VABI _ZNKSt7num_putIcSt19ostreambuf_iteratorIcSt11char_traitsIcEEE5_FputES3_RSt8ios_basecPKcm_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIcSt19ostreambuf_iteratorIcSt11char_traitsIcEEE5_FputES3_RSt8ios_basecPKcmmmm_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIcSt19ostreambuf_iteratorIcSt11char_traitsIcEEE6do_putES3_RSt8ios_basecPKv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIcSt19ostreambuf_iteratorIcSt11char_traitsIcEEE6do_putES3_RSt8ios_basecb_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIcSt19ostreambuf_iteratorIcSt11char_traitsIcEEE6do_putES3_RSt8ios_basecd_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIcSt19ostreambuf_iteratorIcSt11char_traitsIcEEE6do_putES3_RSt8ios_basece_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIcSt19ostreambuf_iteratorIcSt11char_traitsIcEEE6do_putES3_RSt8ios_basecl_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIcSt19ostreambuf_iteratorIcSt11char_traitsIcEEE6do_putES3_RSt8ios_basecm_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIcSt19ostreambuf_iteratorIcSt11char_traitsIcEEE6do_putES3_RSt8ios_basecx_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIcSt19ostreambuf_iteratorIcSt11char_traitsIcEEE6do_putES3_RSt8ios_basecy_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE3putES3_RSt8ios_basewPKv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE3putES3_RSt8ios_basewb_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE3putES3_RSt8ios_basewd_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE3putES3_RSt8ios_basewe_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE3putES3_RSt8ios_basewl_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE3putES3_RSt8ios_basewm_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE3putES3_RSt8ios_basewx_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE3putES3_RSt8ios_basewy_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE5_FputES3_RSt8ios_basewPKcm_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE5_FputES3_RSt8ios_basewPKcmmmm_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE5_IputES3_RSt8ios_basewPcm_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE6do_putES3_RSt8ios_basewPKv_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE6do_putES3_RSt8ios_basewb_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE6do_putES3_RSt8ios_basewd_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE6do_putES3_RSt8ios_basewe_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE6do_putES3_RSt8ios_basewl_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE6do_putES3_RSt8ios_basewm_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE6do_putES3_RSt8ios_basewx_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

int APS5_VABI _ZNKSt7num_putIwSt19ostreambuf_iteratorIwSt11char_traitsIwEEE6do_putES3_RSt8ios_basewy_nid_postfix() {
    NotImplemented_nid_no_patch(__func__);
    return 0;
}
}
