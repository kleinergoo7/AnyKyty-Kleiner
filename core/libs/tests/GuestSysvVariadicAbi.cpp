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
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

static_assert(sizeof(VaList) == 24);
static_assert(offsetof(VaList, gp_offset) == 0);
static_assert(offsetof(VaList, fp_offset) == 4);
static_assert(offsetof(VaList, overflow_arg_area) == 8);
static_assert(offsetof(VaList, reg_save_area) == 16);

extern "C" {

long long APS5_VABI Aps5AbiInts(int first, ...);
double APS5_VABI Aps5AbiDoubles(double first, ...);
double APS5_VABI Aps5AbiMixed(int first, double second, ...);
long long APS5_VABI Aps5AbiCopy(int first, ...);
long long APS5_VABI Aps5AbiReentrant(int first, ...);

long long APS5_VABI GenGp0(...);
long long APS5_VABI GenGp1(int first, ...);
long long APS5_VABI GenGp2(int first, int second, ...);
long long APS5_VABI GenGp3(int first, int second, int third, ...);
long long APS5_VABI GenGp4(int first, int second, int third, int fourth, ...);
long long APS5_VABI GenGp5(int first, int second, int third, int fourth, int fifth, ...);
long long APS5_VABI GenGp6(int first, int second, int third, int fourth, int fifth, int sixth, ...);

double APS5_VABI GenFp0(...);
double APS5_VABI GenFp1(double first, ...);
double APS5_VABI GenFp7(double first, double second, double third, double fourth, double fifth, double sixth, double seventh, ...);
double APS5_VABI GenFp8(double first, double second, double third, double fourth, double fifth, double sixth, double seventh, double eighth, ...);
void APS5_VABI Aps5AbiThrow(int first, ...);

}

#if APS5_SYSV_VA_EXPLICIT
extern "C" [[gnu::naked]] long long APS5_VABI Aps5AbiInts(int first, ...) {
    APS5_SYSV_VA_WRAPPER(Aps5AbiInts, 1, 0);
}
#endif
APS5_VA_BODY_INTRO long long APS5_VABI APS5_VA_BODY(Aps5AbiInts)(int first APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, first);
    long long total = first;
    for (int i = 0; i < 10; ++i) total += APS5_SYSV_VA_ARG(args, int);
    APS5_SYSV_VA_END(args);
    return total;
}

#if APS5_SYSV_VA_EXPLICIT
extern "C" [[gnu::naked]] double APS5_VABI Aps5AbiDoubles(double first, ...) {
    APS5_SYSV_VA_WRAPPER(Aps5AbiDoubles, 0, 1);
}
#endif
APS5_VA_BODY_INTRO double APS5_VABI APS5_VA_BODY(Aps5AbiDoubles)(double first APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, first);
    double total = first;
    for (int i = 0; i < 12; ++i) total += APS5_SYSV_VA_ARG(args, double);
    APS5_SYSV_VA_END(args);
    return total;
}

#if APS5_SYSV_VA_EXPLICIT
extern "C" [[gnu::naked]] double APS5_VABI Aps5AbiMixed(int first, double second, ...) {
    APS5_SYSV_VA_WRAPPER(Aps5AbiMixed, 1, 1);
}
#endif
APS5_VA_BODY_INTRO double APS5_VABI APS5_VA_BODY(Aps5AbiMixed)(int first, double second APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, second);
    long long integerTotal = first;
    double floatingTotal = second;
    for (int i = 0; i < 9; ++i) {
        integerTotal += APS5_SYSV_VA_ARG(args, int);
        floatingTotal += APS5_SYSV_VA_ARG(args, double);
    }
    APS5_SYSV_VA_END(args);
    return static_cast<double>(integerTotal) + floatingTotal;
}

#if APS5_SYSV_VA_EXPLICIT
extern "C" [[gnu::naked]] long long APS5_VABI Aps5AbiCopy(int first, ...) {
    APS5_SYSV_VA_WRAPPER(Aps5AbiCopy, 1, 0);
}
#endif
APS5_VA_BODY_INTRO long long APS5_VABI APS5_VA_BODY(Aps5AbiCopy)(int first APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, first);
    const int head = APS5_SYSV_VA_ARG(args, int);
#if APS5_SYSV_VA_EXPLICIT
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
    APS5_SYSV_VA_END(args);
    APS5_SYSV_VA_END(copy);
    (void)first;
    return original == duplicated ? original : -1;
}

#if APS5_SYSV_VA_EXPLICIT
extern "C" [[gnu::naked]] long long APS5_VABI Aps5AbiReentrant(int first, ...) {
    APS5_SYSV_VA_WRAPPER(Aps5AbiReentrant, 1, 0);
}
#endif
APS5_VA_BODY_INTRO long long APS5_VABI APS5_VA_BODY(Aps5AbiReentrant)(int first APS5_VA_TAIL) {
    APS5_SYSV_VA_LIST args;
    APS5_SYSV_VA_START(args, first);
    const int inner = APS5_SYSV_VA_ARG(args, int);
    const long long nested = Aps5AbiInts(100, inner, inner + 1, inner + 2, inner + 3, inner + 4,
        inner + 5, inner + 6, inner + 7, inner + 8, inner + 9);
    const int tail = APS5_SYSV_VA_ARG(args, int);
    APS5_SYSV_VA_END(args);
    return nested + tail + first;
}

#if defined(__clang__)

extern "C" [[gnu::naked]] long long APS5_VABI GenGp0(...) {
    APS5_SYSV_VA_WRAPPER(GenGp0, 0, 0);
}
extern "C" [[gnu::used]] long long APS5_VABI GenGp0__aps5_body(VaList* context) {
    long long total = 0;
    for (int i = 0; i < 8; ++i) total += aps5_sysv_va_arg<int>(context);
    return total;
}

extern "C" [[gnu::naked]] long long APS5_VABI GenGp1(int first, ...) {
    APS5_SYSV_VA_WRAPPER(GenGp1, 1, 0);
}
extern "C" [[gnu::used]] long long APS5_VABI GenGp1__aps5_body(int first, VaList* context) {
    long long total = first;
    for (int i = 0; i < 8; ++i) total += aps5_sysv_va_arg<int>(context);
    return total;
}

extern "C" [[gnu::naked]] long long APS5_VABI GenGp2(int first, int second, ...) {
    APS5_SYSV_VA_WRAPPER(GenGp2, 2, 0);
}
extern "C" [[gnu::used]] long long APS5_VABI GenGp2__aps5_body(int first, int second, VaList* context) {
    long long total = first + second;
    for (int i = 0; i < 8; ++i) total += aps5_sysv_va_arg<int>(context);
    return total;
}

extern "C" [[gnu::naked]] long long APS5_VABI GenGp3(int first, int second, int third, ...) {
    APS5_SYSV_VA_WRAPPER(GenGp3, 3, 0);
}
extern "C" [[gnu::used]] long long APS5_VABI GenGp3__aps5_body(int first, int second, int third, VaList* context) {
    long long total = first + second + third;
    for (int i = 0; i < 8; ++i) total += aps5_sysv_va_arg<int>(context);
    return total;
}

extern "C" [[gnu::naked]] long long APS5_VABI GenGp4(int first, int second, int third, int fourth, ...) {
    APS5_SYSV_VA_WRAPPER(GenGp4, 4, 0);
}
extern "C" [[gnu::used]] long long APS5_VABI GenGp4__aps5_body(int first, int second, int third, int fourth, VaList* context) {
    long long total = first + second + third + fourth;
    for (int i = 0; i < 8; ++i) total += aps5_sysv_va_arg<int>(context);
    return total;
}

extern "C" [[gnu::naked]] long long APS5_VABI GenGp5(int first, int second, int third, int fourth, int fifth, ...) {
    APS5_SYSV_VA_WRAPPER(GenGp5, 5, 0);
}
extern "C" [[gnu::used]] long long APS5_VABI GenGp5__aps5_body(int first, int second, int third, int fourth, int fifth, VaList* context) {
    long long total = first + second + third + fourth + fifth;
    for (int i = 0; i < 8; ++i) total += aps5_sysv_va_arg<int>(context);
    return total;
}

extern "C" [[gnu::naked]] long long APS5_VABI GenGp6(int first, int second, int third, int fourth, int fifth, int sixth, ...) {
    APS5_SYSV_VA_WRAPPER(GenGp6, 6, 0);
}
extern "C" [[gnu::used]] long long APS5_VABI GenGp6__aps5_body(int first, int second, int third, int fourth, int fifth, int sixth, VaList* context) {
    long long total = first + second + third + fourth + fifth + sixth;
    for (int i = 0; i < 8; ++i) total += aps5_sysv_va_arg<int>(context);
    return total;
}

extern "C" [[gnu::naked]] double APS5_VABI GenFp0(...) {
    APS5_SYSV_VA_WRAPPER(GenFp0, 0, 0);
}
extern "C" [[gnu::used]] double APS5_VABI GenFp0__aps5_body(VaList* context) {
    double total = 0;
    for (int i = 0; i < 10; ++i) total += aps5_sysv_va_arg<double>(context);
    return total;
}

extern "C" [[gnu::naked]] double APS5_VABI GenFp1(double first, ...) {
    APS5_SYSV_VA_WRAPPER(GenFp1, 0, 1);
}
extern "C" [[gnu::used]] double APS5_VABI GenFp1__aps5_body(double first, VaList* context) {
    double total = first;
    for (int i = 0; i < 10; ++i) total += aps5_sysv_va_arg<double>(context);
    return total;
}

extern "C" [[gnu::naked]] double APS5_VABI GenFp7(double first, double second, double third, double fourth, double fifth, double sixth, double seventh, ...) {
    APS5_SYSV_VA_WRAPPER(GenFp7, 0, 7);
}
extern "C" [[gnu::used]] double APS5_VABI GenFp7__aps5_body(double first, double second, double third, double fourth, double fifth, double sixth, double seventh, VaList* context) {
    double total = first + second + third + fourth + fifth + sixth + seventh;
    for (int i = 0; i < 10; ++i) total += aps5_sysv_va_arg<double>(context);
    return total;
}

extern "C" [[gnu::naked]] double APS5_VABI GenFp8(double first, double second, double third, double fourth, double fifth, double sixth, double seventh, double eighth, ...) {
    APS5_SYSV_VA_WRAPPER(GenFp8, 0, 8);
}
extern "C" [[gnu::used]] double APS5_VABI GenFp8__aps5_body(double first, double second, double third, double fourth, double fifth, double sixth, double seventh, double eighth, VaList* context) {
    double total = first + second + third + fourth + fifth + sixth + seventh + eighth;
    for (int i = 0; i < 10; ++i) total += aps5_sysv_va_arg<double>(context);
    return total;
}

#endif

#if !APS5_SYSV_VA_EXPLICIT

#if defined(_WIN32) && !defined(__clang__)
// GCC MinGW's __builtin_sysv_va_* operate on the System V convention, so the
// reader itself must be a System V variadic function rather than the default
// Microsoft-ABI one. The other paths use the platform's native va_list and ABI.
#define APS5_TEST_NATIVE_ABI APS5_VABI
#define APS5_TEST_NATIVE_LIST __builtin_sysv_va_list
#define APS5_TEST_NATIVE_START(list, last) __builtin_sysv_va_start(list, last)
#define APS5_TEST_NATIVE_ARG(list, type) __builtin_va_arg(list, type)
#define APS5_TEST_NATIVE_END(list) __builtin_sysv_va_end(list)
#else
#define APS5_TEST_NATIVE_ABI
#define APS5_TEST_NATIVE_LIST va_list
#define APS5_TEST_NATIVE_START(list, last) va_start(list, last)
#define APS5_TEST_NATIVE_ARG(list, type) va_arg(list, type)
#define APS5_TEST_NATIVE_END(list) va_end(list)
#endif

static long long APS5_TEST_NATIVE_ABI NativeReaderMatches(int first, ...) {
    APS5_TEST_NATIVE_LIST native;
    APS5_TEST_NATIVE_START(native, first);
    VaList shared;
    std::memcpy(&shared, &native, sizeof(shared));
    long long total = 0;
    for (int i = 0; i < 8; ++i) {
        const int nativeValue = APS5_TEST_NATIVE_ARG(native, int);
        const int sharedValue = aps5_sysv_va_arg<int>(&shared);
        if (nativeValue != sharedValue) total = -1000000;
        total += sharedValue;
    }
    APS5_TEST_NATIVE_END(native);
    return total;
}

static double APS5_TEST_NATIVE_ABI NativeReaderMatchesDoubles(double first, ...) {
    APS5_TEST_NATIVE_LIST native;
    APS5_TEST_NATIVE_START(native, first);
    VaList shared;
    std::memcpy(&shared, &native, sizeof(shared));
    double total = first;
    for (int i = 0; i < 10; ++i) {
        const double nativeValue = APS5_TEST_NATIVE_ARG(native, double);
        const double sharedValue = aps5_sysv_va_arg<double>(&shared);
        if (nativeValue != sharedValue) total = -1000000.0;
        total += sharedValue;
    }
    APS5_TEST_NATIVE_END(native);
    return total;
}

static long double APS5_TEST_NATIVE_ABI NativeReaderMatchesLongDouble(long double first, ...) {
    APS5_TEST_NATIVE_LIST native;
    APS5_TEST_NATIVE_START(native, first);
    VaList shared;
    std::memcpy(&shared, &native, sizeof(shared));
    long double total = first;
    for (int i = 0; i < 3; ++i) {
        const long double nativeValue = APS5_TEST_NATIVE_ARG(native, long double);
        const long double sharedValue = aps5_sysv_va_arg<long double>(&shared);
        if (nativeValue != sharedValue) total = -1000000.0L;
        total += sharedValue;
    }
    APS5_TEST_NATIVE_END(native);
    return total;
}

#endif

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

#if defined(__clang__)
    failures += Require(GenGp0(1, 2, 3, 4, 5, 6, 7, 8) == 36, "generated wrapper with no named GP registers");
    failures += Require(GenGp1(1, 2, 3, 4, 5, 6, 7, 8, 9) == 45, "generated wrapper with one named GP register");
    failures += Require(GenGp2(1, 2, 3, 4, 5, 6, 7, 8, 9, 10) == 55, "generated wrapper with two named GP registers");
    failures += Require(GenGp3(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11) == 66, "generated wrapper with three named GP registers");
    failures += Require(GenGp4(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12) == 78, "generated wrapper with four named GP registers");
    failures += Require(GenGp5(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13) == 91, "generated wrapper with five named GP registers");
    failures += Require(GenGp6(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14) == 105, "generated wrapper with six named GP registers");
    failures += Require(std::fabs(GenFp0(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0) - 55.0) < 1e-9, "generated wrapper with no named FP registers");
    failures += Require(std::fabs(GenFp1(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0, 11.0) - 66.0) < 1e-9, "generated wrapper with one named FP register");
    failures += Require(std::fabs(GenFp7(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0, 11.0, 12.0, 13.0, 14.0, 15.0, 16.0, 17.0) - 153.0) < 1e-9, "generated wrapper with seven named FP registers");
    failures += Require(std::fabs(GenFp8(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0, 11.0, 12.0, 13.0, 14.0, 15.0, 16.0, 17.0, 18.0) - 171.0) < 1e-9, "generated wrapper with eight named FP registers");
#endif

#if defined(__clang__) && !defined(_WIN32)
    int caught = 0;
    try {
        Aps5AbiThrow(7, 35);
    } catch (int value) {
        caught = value;
    }
    failures += Require(caught == 42, "exception unwinds through the generated wrapper");
#endif

#if !APS5_SYSV_VA_EXPLICIT
    failures += Require(NativeReaderMatches(0, 1, 2, 3, 4, 5, 6, 7, 8) == 36, "shared reader matches native integer consumption");
    failures += Require(std::fabs(NativeReaderMatchesDoubles(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0, 11.0) - 66.0) < 1e-9,
        "shared reader matches native floating-point consumption");
    failures += Require(std::fabs(static_cast<double>(NativeReaderMatchesLongDouble(1.0L, 2.0L, 3.0L, 4.0L) - 10.0L)) < 1e-9,
        "shared reader matches native long double consumption");
#endif

    if (failures == 0) std::puts("guest_sysv_variadic_abi: ok");
    return failures == 0 ? 0 : 1;
}
