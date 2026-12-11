// L4-BOOT2
// L4-RUNTIME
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

// Installed by the host module's L4 runtime source. The entry calls it once
// when no dependencies are installed yet, so the guest type table is
// snapshotted at the first redirected call (guest memory is certainly live
// then) and never at an uncertain module-load moment. Undefined in the
// standalone tests, where it stays null.
#if defined(__GNUC__) || defined(__clang__)
extern "C" void KytyL4EnsureDependencies() __attribute__((weak, visibility("hidden")));
#endif

// Guest ABI entry: RDI = output, RSI = descriptor, RAX = return code.
extern "C" std::uint64_t KytyL4DescriptorPacker(const std::uint64_t output, const std::uint64_t descriptor) {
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
    return result;
}

}
