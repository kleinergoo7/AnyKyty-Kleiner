// L4-BOOT2
// L4-RUNTIME
// L4-RUNTIME2
// L4-RUNTIME3
#include <l4/GuestAbi.hpp>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>

namespace L4 {

namespace {

// Installed once during host-module initialization. The ready flag publishes
// the struct to guest threads (release/acquire); the hot path is one atomic
// load after installation.
GuestAbiDependencies gDependencies{};
std::atomic<bool> gReady{false};

std::uint64_t ReadUnsigned(const std::uint64_t address, const std::size_t bytes) {
    std::array<std::byte, 8> buffer{};
    gDependencies.Memory.Read(address, std::span<std::byte>(buffer.data(), bytes));
    std::uint64_t value = 0;
    std::memcpy(&value, buffer.data(), bytes);
    return value;
}

void DirectRead(const std::uint64_t address, const std::span<std::byte> destination) {
    std::memcpy(destination.data(), reinterpret_cast<const void*>(address), destination.size());
}

void DirectWrite(const std::uint64_t address, const std::span<const std::byte> source) {
    std::memcpy(reinterpret_cast<void*>(address), source.data(), source.size());
}

// L4-RUNTIME3: probe mode. KYTY_L4_PROBE_DESC=1 dumps the raw 0x28 descriptor
// bytes at entry, before any field interpretation, plus the 16 output bytes
// before and after the native packer. It is diagnostic only, throttled (first
// 32 invocations, then every 64th) and never throws: a failed read prints as
// unreadable instead of disturbing the guest call.
std::atomic<std::uint64_t> gProbeCount{0};

bool ProbeEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("KYTY_L4_PROBE_DESC");
        return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

bool ProbeThrottled(const std::uint64_t n) {
    return n <= 32 || (n % 64) == 0;
}

bool ProbeRead(const std::uint64_t address, const std::span<std::byte> destination) {
    if (address == 0 || !gReady.load(std::memory_order_acquire)) return false;
    try {
        gDependencies.Memory.Read(address, destination);
        return true;
    } catch (...) {
        return false;
    }
}

std::string HexBytes(const std::span<const std::byte> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const std::byte byte : bytes) {
        const auto value = static_cast<unsigned>(byte);
        text.push_back(digits[(value >> 4u) & 0xFu]);
        text.push_back(digits[value & 0xFu]);
    }
    return text;
}

void ProbeEntry(const std::uint64_t output, const std::uint64_t descriptor, const std::uint64_t n) {
    if (!ProbeThrottled(n)) return;
    std::array<std::byte, 0x28> raw{};
    std::array<std::byte, 16> outBefore{};
    const bool rawOk = ProbeRead(descriptor, raw);
    const bool outOk = ProbeRead(output, outBefore);
    std::fprintf(stderr, "[kyty-l4-probe] n=%llu entry out=0x%llx desc=0x%llx desc28=%s out16_before=%s\n",
                 static_cast<unsigned long long>(n),
                 static_cast<unsigned long long>(output),
                 static_cast<unsigned long long>(descriptor),
                 rawOk ? HexBytes(raw).c_str() : "(unreadable)",
                 outOk ? HexBytes(outBefore).c_str() : "(unreadable)");
    std::fflush(stderr);
}

void ProbeExit(const std::uint64_t output, const std::uint64_t descriptor, const std::uint64_t n, const std::uint64_t result) {
    if (!ProbeThrottled(n)) return;
    std::array<std::byte, 16> outAfter{};
    const bool outOk = ProbeRead(output, outAfter);
    std::fprintf(stderr, "[kyty-l4-probe] n=%llu exit out=0x%llx desc=0x%llx out16_after=%s result=0x%llx\n",
                 static_cast<unsigned long long>(n),
                 static_cast<unsigned long long>(output),
                 static_cast<unsigned long long>(descriptor),
                 outOk ? HexBytes(outAfter).c_str() : "(unreadable)",
                 static_cast<unsigned long long>(result));
    std::fflush(stderr);
}

}

// L4-RUNTIME2: the fallback trampoline address, published by the host module
// before the first entry call. The naked entry reads the symbol directly, the
// implementation reads it through FallbackTrampoline(). Hidden so the
// assembly's direct RIP-relative reference is valid in a shared object.
extern "C" {
__attribute__((visibility("hidden"))) std::uint64_t KytyL4FallbackTrampoline = 0;
}

GuestMemoryOps DefaultGuestMemoryOps() {
    return {DirectRead, DirectWrite};
}

void InstallGuestAbiDependencies(const GuestAbiDependencies& dependencies) {
    gDependencies = dependencies;
    gReady.store(true, std::memory_order_release);
}

GuestAbiDependencies CurrentGuestAbiDependencies() {
    return gDependencies;
}

void SetFallbackTrampoline(const std::uint64_t address) {
    KytyL4FallbackTrampoline = address;
}

std::uint64_t FallbackTrampoline() {
    return KytyL4FallbackTrampoline;
}

// Installed by the host module's L4 runtime source. The entry calls it once
// when no dependencies are installed yet, so the guest type table is
// snapshotted at the first redirected call (guest memory is certainly live
// then) and never at an uncertain module-load moment. Undefined in the
// standalone tests, where it stays null.
#if defined(__GNUC__) || defined(__clang__)
extern "C" void KytyL4EnsureDependencies() __attribute__((weak, visibility("hidden")));
#endif

namespace {

// L4-RUNTIME2: two-word return so the entry can distinguish "the native code
// produced this guest return code" from "the native code could not run, replay
// the guest entry". SysV returns the two integer eightbytes in RAX:RDX; the
// assembly entry below depends on that (static_assert at the definition).
struct EntryResult {
    std::uint64_t Code;
    std::uint64_t Fallback;
};

static_assert(sizeof(EntryResult) == 16, "the entry assembly expects RAX:RDX");

}

// L4-RUNTIME2/L4-RUNTIME3: on any native error the guest function must still
// run. The relinker preserves the displaced entry bytes after the redirected
// function and the host module turns them into a trampoline. The guest at
// 0x175FE50 also returns early on every error (LAB_0135ffdb only checks the
// canary and returns the code without writing the output), but running the
// real function keeps the caller-visible register clobber set identical to a
// normal run; the native C++ path clobbers a different volatile set than the
// small guest function, and a caller compiled with interprocedural register
// allocation can depend on that set. Falling back on every error is therefore
// strictly safer than returning the native error directly.
extern "C" __attribute__((used, visibility("hidden"))) EntryResult
KytyL4DescriptorPackerImpl(const std::uint64_t output, const std::uint64_t descriptor) {
    std::uint64_t result = DescriptorErrorUnavailable;
    const std::uint64_t probe = ProbeEnabled() ? gProbeCount.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
    try {
#if defined(__GNUC__) || defined(__clang__)
        if (!gReady.load(std::memory_order_acquire) && KytyL4EnsureDependencies != nullptr) KytyL4EnsureDependencies();
#endif
        if (probe != 0) {
            try { ProbeEntry(output, descriptor, probe); } catch (...) {}
        }
        if (gReady.load(std::memory_order_acquire) && gDependencies.Types != nullptr) {
            DescriptorFields fields{};
            fields.Base = ReadUnsigned(descriptor + 0x00u, 8);
            fields.Field1 = ReadUnsigned(descriptor + 0x08u, 8);
            // L4-RUNTIME3: the guest reads a full dword at +0x0C
            // (`mov ebx, dword ptr [rsi+0xc]`; decompile uVar5 =
            // *(uint *)(RSI+0xc), compared zero-extended against 0x4D), which
            // is the high dword of the qword at +0x08. The 32-bit type is
            // therefore correct and values above 0x4D (including garbage such
            // as 0xdb854806) are rejected exactly like the guest.
            fields.Type = static_cast<std::uint32_t>(fields.Field1 >> 32u);
            fields.Field2 = ReadUnsigned(descriptor + 0x10u, 4);
            fields.Stride = static_cast<std::uint32_t>(ReadUnsigned(descriptor + 0x14u, 4));
            fields.Size = ReadUnsigned(descriptor + 0x18u, 8);
            fields.Field4 = ReadUnsigned(descriptor + 0x20u, 8);
            fields.Flags = static_cast<std::uint8_t>(ReadUnsigned(descriptor + 0x24u, 1));

            PackedDescriptor packed{};
            result = NativeDescriptorPacker(fields, packed, *gDependencies.Types, gDependencies.RangeCheck);
            if (result == DescriptorOk) {
                std::array<std::byte, 16> bytes{};
                std::memcpy(bytes.data() + 0, &packed.Word0, sizeof(packed.Word0));
                std::memcpy(bytes.data() + 4, &packed.Word1, sizeof(packed.Word1));
                std::memcpy(bytes.data() + 8, &packed.Word2, sizeof(packed.Word2));
                std::memcpy(bytes.data() + 12, &packed.Word3, sizeof(packed.Word3));
                gDependencies.Memory.Write(output, bytes);
            }
        }
    } catch (const std::invalid_argument&) {
        // A malformed type table or an out-of-range type: the guest packer's
        // own type check returns DescriptorErrorType for this class.
        result = DescriptorErrorType;
    } catch (...) {
        result = DescriptorErrorUnavailable;
    }
    if (probe != 0) {
        try { ProbeExit(output, descriptor, probe, result); } catch (...) {}
    }
    try {
        if (gReady.load(std::memory_order_acquire) && gDependencies.Observe != nullptr)
            gDependencies.Observe(output, descriptor, result);
    } catch (...) {
        // The observer is diagnostic; it must never escape the naked entry.
    }
    // L4-RUNTIME3: fall back to the guest code for every error, not only for
    // the unavailable sentinel. The guest decides correctly and its register
    // clobbers match a normal run.
    const bool fallback = result != DescriptorOk && KytyL4FallbackTrampoline != 0;
    return {result, fallback ? 1u : 0u};
}

// Guest ABI entry: RDI = output, RSI = descriptor, RAX = return code.
//
// L4-RUNTIME2: the entry saves the guest arguments before the C++ call (which
// may clobber them) and, when the native path cannot run, restores the exact
// entry state before jumping to the fallback trampoline. The trampoline
// replays the displaced entry bytes and continues at the first untouched guest
// instruction, so the guest sees a normal call.
//
// L4-RUNTIME3: the entry now saves and restores every SysV volatile register
// (RAX, RCX, RDX, RSI, RDI, R8-R11 and XMM0-15) around the implementation, not
// just RDI/RSI. The guest function preserves most of them on its early error
// paths, so a caller built with interprocedural register allocation may rely
// on that; the C++ implementation would otherwise clobber them and diverge
// even when it returns the same error code. On the fallback path every
// register is restored to its entry value, so the replayed guest code starts
// from exactly the state of a normal call.
//
// Frame (0x158 bytes, 6 pushes then 344 = 8 mod 16 keeps the call aligned):
//   0x00 RAX  0x08 RCX  0x10 RDX  0x18 RSI  0x20 RDI
//   0x28 R8   0x30 R9   0x38 R10  0x40 R11
//   0x50..0x14F XMM0..XMM15 (16 bytes each)
#if defined(__x86_64__) && !defined(_WIN32)
extern "C" __attribute__((naked)) std::uint64_t KytyL4DescriptorPacker(std::uint64_t, std::uint64_t) {
    __asm__ volatile(
        "pushq %rbp\n\t"
        "pushq %rbx\n\t"
        "pushq %r12\n\t"
        "pushq %r13\n\t"
        "pushq %r14\n\t"
        "pushq %r15\n\t"
        "subq $0x158, %rsp\n\t"
        "movq %rax, 0x00(%rsp)\n\t"
        "movq %rcx, 0x08(%rsp)\n\t"
        "movq %rdx, 0x10(%rsp)\n\t"
        "movq %rsi, 0x18(%rsp)\n\t"
        "movq %rdi, 0x20(%rsp)\n\t"
        "movq %r8,  0x28(%rsp)\n\t"
        "movq %r9,  0x30(%rsp)\n\t"
        "movq %r10, 0x38(%rsp)\n\t"
        "movq %r11, 0x40(%rsp)\n\t"
        "movdqu %xmm0,  0x50(%rsp)\n\t"
        "movdqu %xmm1,  0x60(%rsp)\n\t"
        "movdqu %xmm2,  0x70(%rsp)\n\t"
        "movdqu %xmm3,  0x80(%rsp)\n\t"
        "movdqu %xmm4,  0x90(%rsp)\n\t"
        "movdqu %xmm5,  0xa0(%rsp)\n\t"
        "movdqu %xmm6,  0xb0(%rsp)\n\t"
        "movdqu %xmm7,  0xc0(%rsp)\n\t"
        "movdqu %xmm8,  0xd0(%rsp)\n\t"
        "movdqu %xmm9,  0xe0(%rsp)\n\t"
        "movdqu %xmm10, 0xf0(%rsp)\n\t"
        "movdqu %xmm11, 0x100(%rsp)\n\t"
        "movdqu %xmm12, 0x110(%rsp)\n\t"
        "movdqu %xmm13, 0x120(%rsp)\n\t"
        "movdqu %xmm14, 0x130(%rsp)\n\t"
        "movdqu %xmm15, 0x140(%rsp)\n\t"
        "call KytyL4DescriptorPackerImpl\n\t"
        "testq %rdx, %rdx\n\t"
        "jne 1f\n\t"
        // Native return: restore every volatile register except RAX (result).
        "movdqu 0x50(%rsp), %xmm0\n\t"
        "movdqu 0x60(%rsp), %xmm1\n\t"
        "movdqu 0x70(%rsp), %xmm2\n\t"
        "movdqu 0x80(%rsp), %xmm3\n\t"
        "movdqu 0x90(%rsp), %xmm4\n\t"
        "movdqu 0xa0(%rsp), %xmm5\n\t"
        "movdqu 0xb0(%rsp), %xmm6\n\t"
        "movdqu 0xc0(%rsp), %xmm7\n\t"
        "movdqu 0xd0(%rsp), %xmm8\n\t"
        "movdqu 0xe0(%rsp), %xmm9\n\t"
        "movdqu 0xf0(%rsp), %xmm10\n\t"
        "movdqu 0x100(%rsp), %xmm11\n\t"
        "movdqu 0x110(%rsp), %xmm12\n\t"
        "movdqu 0x120(%rsp), %xmm13\n\t"
        "movdqu 0x130(%rsp), %xmm14\n\t"
        "movdqu 0x140(%rsp), %xmm15\n\t"
        "movq 0x08(%rsp), %rcx\n\t"
        "movq 0x10(%rsp), %rdx\n\t"
        "movq 0x18(%rsp), %rsi\n\t"
        "movq 0x20(%rsp), %rdi\n\t"
        "movq 0x28(%rsp), %r8\n\t"
        "movq 0x30(%rsp), %r9\n\t"
        "movq 0x38(%rsp), %r10\n\t"
        "movq 0x40(%rsp), %r11\n\t"
        "addq $0x158, %rsp\n\t"
        "popq %r15\n\t"
        "popq %r14\n\t"
        "popq %r13\n\t"
        "popq %r12\n\t"
        "popq %rbx\n\t"
        "popq %rbp\n\t"
        "ret\n\t"
        // Fallback: restore the complete entry state, then replay the guest.
        "1:\n\t"
        "movdqu 0x50(%rsp), %xmm0\n\t"
        "movdqu 0x60(%rsp), %xmm1\n\t"
        "movdqu 0x70(%rsp), %xmm2\n\t"
        "movdqu 0x80(%rsp), %xmm3\n\t"
        "movdqu 0x90(%rsp), %xmm4\n\t"
        "movdqu 0xa0(%rsp), %xmm5\n\t"
        "movdqu 0xb0(%rsp), %xmm6\n\t"
        "movdqu 0xc0(%rsp), %xmm7\n\t"
        "movdqu 0xd0(%rsp), %xmm8\n\t"
        "movdqu 0xe0(%rsp), %xmm9\n\t"
        "movdqu 0xf0(%rsp), %xmm10\n\t"
        "movdqu 0x100(%rsp), %xmm11\n\t"
        "movdqu 0x110(%rsp), %xmm12\n\t"
        "movdqu 0x120(%rsp), %xmm13\n\t"
        "movdqu 0x130(%rsp), %xmm14\n\t"
        "movdqu 0x140(%rsp), %xmm15\n\t"
        "movq 0x00(%rsp), %rax\n\t"
        "movq 0x08(%rsp), %rcx\n\t"
        "movq 0x10(%rsp), %rdx\n\t"
        "movq 0x18(%rsp), %rsi\n\t"
        "movq 0x20(%rsp), %rdi\n\t"
        "movq 0x28(%rsp), %r8\n\t"
        "movq 0x30(%rsp), %r9\n\t"
        "movq 0x38(%rsp), %r10\n\t"
        "movq 0x40(%rsp), %r11\n\t"
        "addq $0x158, %rsp\n\t"
        "popq %r15\n\t"
        "popq %r14\n\t"
        "popq %r13\n\t"
        "popq %r12\n\t"
        "popq %rbx\n\t"
        "popq %rbp\n\t"
        "jmp *KytyL4FallbackTrampoline(%rip)\n\t");
}
#else
extern "C" std::uint64_t KytyL4DescriptorPacker(const std::uint64_t output, const std::uint64_t descriptor) {
    return KytyL4DescriptorPackerImpl(output, descriptor).Code;
}
#endif

}
