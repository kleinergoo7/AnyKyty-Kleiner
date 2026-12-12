// L4-BOOT2
// L4-RUNTIME
// L4-RUNTIME2
#include <l4/GuestAbi.hpp>
#include <array>
#include <atomic>
#include <cstring>
#include <stdexcept>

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

// L4-RUNTIME2: on a dependency failure the guest function must still run. The
// relinker preserves the displaced entry bytes after the redirected function
// and the host module turns them into a trampoline. Callers of 0x175FE50
// discard RAX (decompiled 0x93573A0/0x2C6E940/0x2F90380/0x93515B0), so
// returning DescriptorErrorUnavailable leaves their output buffer unwritten
// and they build garbage command buffers from it (observed as
// "sceAgcDcbSetFlip: misaligned command buffer").
extern "C" __attribute__((used, visibility("hidden"))) EntryResult
KytyL4DescriptorPackerImpl(const std::uint64_t output, const std::uint64_t descriptor) {
    std::uint64_t result = DescriptorErrorUnavailable;
    try {
#if defined(__GNUC__) || defined(__clang__)
        if (!gReady.load(std::memory_order_acquire) && KytyL4EnsureDependencies != nullptr) KytyL4EnsureDependencies();
#endif
        if (gReady.load(std::memory_order_acquire) && gDependencies.Types != nullptr) {
            DescriptorFields fields{};
            fields.Base = ReadUnsigned(descriptor + 0x00u, 8);
            fields.Field1 = ReadUnsigned(descriptor + 0x08u, 8);
            // Type is the dword at +0x0C, the high dword of the qword at +0x08.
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
    if (gReady.load(std::memory_order_acquire) && gDependencies.Observe != nullptr)
        gDependencies.Observe(output, descriptor, result);
    const bool fallback = result == DescriptorErrorUnavailable && KytyL4FallbackTrampoline != 0;
    return {result, fallback ? 1u : 0u};
}

// Guest ABI entry: RDI = output, RSI = descriptor, RAX = return code.
//
// L4-RUNTIME2: the entry saves the guest arguments in callee-saved registers
// (the C++ call may clobber RDI/RSI), calls the implementation, and on a
// dependency failure restores the exact entry state (RSP at the return
// address, every callee-saved register as the caller left it) before jumping
// to the fallback trampoline. The trampoline replays the displaced entry bytes
// and continues at the first untouched guest instruction, so the guest sees a
// normal call.
#if defined(__x86_64__) && !defined(_WIN32)
extern "C" __attribute__((naked)) std::uint64_t KytyL4DescriptorPacker(std::uint64_t, std::uint64_t) {
    __asm__ volatile(
        "pushq %rbp\n\t"
        "pushq %r15\n\t"
        "pushq %r12\n\t"
        "pushq %r13\n\t"
        "subq $8, %rsp\n\t"          // entry RSP is 8 mod 16; 4 pushes + 8 keeps the call aligned
        "movq %rdi, %r12\n\t"
        "movq %rsi, %r13\n\t"
        "call KytyL4DescriptorPackerImpl\n\t"
        "addq $8, %rsp\n\t"
        "testq %rdx, %rdx\n\t"
        "jne 1f\n\t"
        "popq %r13\n\t"
        "popq %r12\n\t"
        "popq %r15\n\t"
        "popq %rbp\n\t"
        "ret\n\t"
        "1:\n\t"
        "movq %r12, %rdi\n\t"
        "movq %r13, %rsi\n\t"
        "popq %r13\n\t"
        "popq %r12\n\t"
        "popq %r15\n\t"
        "popq %rbp\n\t"
        "jmp *KytyL4FallbackTrampoline(%rip)\n\t");
}
#else
extern "C" std::uint64_t KytyL4DescriptorPacker(const std::uint64_t output, const std::uint64_t descriptor) {
    return KytyL4DescriptorPackerImpl(output, descriptor).Code;
}
#endif

}
