// Differential coverage for the System V variadic ABI used by guest PRX code.
//
// On Windows/Clang the production path cannot define a SysV variadic function,
// so each function below has a naked assembly wrapper that captures the guest
// GP/XMM registers and the caller stack into a VaList, then calls the real body
// with that explicit context.  On Linux and GCC/MinGW the same source compiles
// to an ordinary SysV variadic function, so this test compares the explicit
// path against the native compiler lowering.

#include "prx/libc/include/General.hpp"

#include <cmath>
#include <cstdio>

#if APS5_SYSV_VA_EXPLICIT
#define APS5_TEST_WRAPPER(name, contextRegister, gpOffset, fpOffset) \
    __asm__ __volatile__( \
        ".seh_proc " #name "\n\t" \
        "pushq %rbp\n\t.seh_pushreg %rbp\n\t" \
        "movq %rsp, %rbp\n\t.seh_setframe %rbp, 0\n\t" \
        "subq $224, %rsp\n\t.seh_stackalloc 224\n\t.seh_endprologue\n\t" \
        "movq %rdi, 16(%rsp)\n\tmovq %rsi, 24(%rsp)\n\tmovq %rdx, 32(%rsp)\n\t" \
        "movq %rcx, 40(%rsp)\n\tmovq %r8, 48(%rsp)\n\tmovq %r9, 56(%rsp)\n\t" \
        "movaps %xmm0, 64(%rsp)\n\tmovaps %xmm1, 80(%rsp)\n\t" \
        "movaps %xmm2, 96(%rsp)\n\tmovaps %xmm3, 112(%rsp)\n\t" \
        "movaps %xmm4, 128(%rsp)\n\tmovaps %xmm5, 144(%rsp)\n\t" \
        "movaps %xmm6, 160(%rsp)\n\tmovaps %xmm7, 176(%rsp)\n\t" \
        "movl $" #gpOffset ", 192(%rsp)\n\tmovl $" #fpOffset ", 196(%rsp)\n\t" \
        "leaq 16(%rbp), %rax\n\tmovq %rax, 200(%rsp)\n\t" \
        "leaq 16(%rsp), %rax\n\tmovq %rax, 208(%rsp)\n\t" \
        "leaq 192(%rsp), " contextRegister "\n\t" \
        "call " #name "__aps5_body\n\tleave\n\tret\n\t.seh_endproc")
#endif

extern "C" {

long long APS5_VABI Aps5AbiInts(int first, ...);
double APS5_VABI Aps5AbiDoubles(double first, ...);
double APS5_VABI Aps5AbiMixed(int first, double second, ...);
long long APS5_VABI Aps5AbiCopy(int first, ...);
long long APS5_VABI Aps5AbiReentrant(int first, ...);

}

#if APS5_SYSV_VA_EXPLICIT
extern "C" long long APS5_VABI Aps5AbiInts(int first, ...) __attribute__((naked)) {
    APS5_TEST_WRAPPER(Aps5AbiInts, "%rsi", 8, 48);
}
#endif
APS5_VA_BODY_INTRO long long APS5_VABI APS5_VA_BODY(Aps5AbiInts)(int first APS5_VA_TAIL) {
#ifdef _WIN32
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, first);
#else
    va_list args;
    va_start(args, first);
#endif
    long long total = first;
    for (int i = 0; i < 10; ++i) total += APS5_SYSV_VA_ARG(args, int);
#ifdef _WIN32
    APS5_SYSV_VA_END(args);
#else
    va_end(args);
#endif
    return total;
}

#if APS5_SYSV_VA_EXPLICIT
extern "C" double APS5_VABI Aps5AbiDoubles(double first, ...) __attribute__((naked)) {
    APS5_TEST_WRAPPER(Aps5AbiDoubles, "%rdi", 0, 64);
}
#endif
APS5_VA_BODY_INTRO double APS5_VABI APS5_VA_BODY(Aps5AbiDoubles)(double first APS5_VA_TAIL) {
#ifdef _WIN32
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, first);
#else
    va_list args;
    va_start(args, first);
#endif
    double total = first;
    for (int i = 0; i < 12; ++i) total += APS5_SYSV_VA_ARG(args, double);
#ifdef _WIN32
    APS5_SYSV_VA_END(args);
#else
    va_end(args);
#endif
    return total;
}

#if APS5_SYSV_VA_EXPLICIT
extern "C" double APS5_VABI Aps5AbiMixed(int first, double second, ...) __attribute__((naked)) {
    APS5_TEST_WRAPPER(Aps5AbiMixed, "%rsi", 8, 64);
}
#endif
APS5_VA_BODY_INTRO double APS5_VABI APS5_VA_BODY(Aps5AbiMixed)(int first, double second APS5_VA_TAIL) {
#ifdef _WIN32
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, second);
#else
    va_list args;
    va_start(args, second);
#endif
    long long integerTotal = first;
    double floatingTotal = second;
    for (int i = 0; i < 9; ++i) {
        integerTotal += APS5_SYSV_VA_ARG(args, int);
        floatingTotal += APS5_SYSV_VA_ARG(args, double);
    }
#ifdef _WIN32
    APS5_SYSV_VA_END(args);
#else
    va_end(args);
#endif
    return static_cast<double>(integerTotal) + floatingTotal;
}

#if APS5_SYSV_VA_EXPLICIT
extern "C" long long APS5_VABI Aps5AbiCopy(int first, ...) __attribute__((naked)) {
    APS5_TEST_WRAPPER(Aps5AbiCopy, "%rsi", 8, 48);
}
#endif
APS5_VA_BODY_INTRO long long APS5_VABI APS5_VA_BODY(Aps5AbiCopy)(int first APS5_VA_TAIL) {
#ifdef _WIN32
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, first);
#else
    va_list args;
    va_start(args, first);
#endif
    const int head = APS5_SYSV_VA_ARG(args, int);
#ifdef _WIN32
    VaList copyStorage = *args;
    APS5_SYSV_VA_LIST copy = &copyStorage;
    APS5_SYSV_VA_COPY(copy, args);
#else
    APS5_SYSV_VA_LIST copy;
    APS5_SYSV_VA_COPY(copy, args);
#endif
    long long original = head;
    long long duplicated = head;
    for (int i = 0; i < 7; ++i) {
        original += APS5_SYSV_VA_ARG(args, int);
        duplicated += APS5_SYSV_VA_ARG(copy, int);
    }
#ifdef _WIN32
    APS5_SYSV_VA_END(args);
    APS5_SYSV_VA_END(copy);
#else
    va_end(args);
    va_end(copy);
#endif
    (void)first;
    return original == duplicated ? original : -1;
}

#if APS5_SYSV_VA_EXPLICIT
extern "C" long long APS5_VABI Aps5AbiReentrant(int first, ...) __attribute__((naked)) {
    APS5_TEST_WRAPPER(Aps5AbiReentrant, "%rsi", 8, 48);
}
#endif
APS5_VA_BODY_INTRO long long APS5_VABI APS5_VA_BODY(Aps5AbiReentrant)(int first APS5_VA_TAIL) {
#ifdef _WIN32
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, first);
#else
    va_list args;
    va_start(args, first);
#endif
    const int inner = APS5_SYSV_VA_ARG(args, int);
    const long long nested = Aps5AbiInts(100, inner, inner + 1, inner + 2, inner + 3, inner + 4,
        inner + 5, inner + 6, inner + 7, inner + 8, inner + 9);
    const int tail = APS5_SYSV_VA_ARG(args, int);
#ifdef _WIN32
    APS5_SYSV_VA_END(args);
#else
    va_end(args);
#endif
    return nested + tail + first;
}

static int Require(bool condition, const char* message) {
    if (condition) return 0;
    std::fprintf(stderr, "FAILED: %s\n", message);
    return 1;
}

int main() {
    int failures = 0;
    failures += Require(Aps5AbiInts(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11) == 66, "integer register and stack arguments");
    failures += Require(std::fabs(Aps5AbiDoubles(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0, 11.0, 12.0, 13.0) - 91.0) < 1e-9,
        "floating-point register and stack arguments");
    failures += Require(std::fabs(Aps5AbiMixed(1, 1.5, 2, 2.5, 3, 3.5, 4, 4.5, 5, 5.5,
        6, 6.5, 7, 7.5, 8, 8.5, 9, 9.5, 10, 10.5) - 115.0) < 1e-9,
        "mixed integer and floating-point arguments");
    failures += Require(Aps5AbiCopy(100, 1, 2, 3, 4, 5, 6, 7, 8) == 36, "va_copy from a consumed list");
    failures += Require(Aps5AbiReentrant(5, 1, 2) == 162, "reentrant variadic calls preserve the outer list");
    if (failures == 0) std::puts("guest_sysv_variadic_abi: ok");
    return failures == 0 ? 0 : 1;
}
