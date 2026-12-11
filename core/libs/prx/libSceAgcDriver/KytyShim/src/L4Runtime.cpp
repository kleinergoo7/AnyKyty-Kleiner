// L4-RUNTIME
//
// Runtime wiring for the L4 static redirect of the descriptor packer
// (guest VA 0x175FE50). The relinker renames one unused guest import to
// "KytyL4DescriptorPacker"; the post-build NID patch step turns this module's
// plain extern "C" export into the matching NID, so the loader binds both.
//
// Dependencies are installed lazily on the first redirected call (see the
// weak KytyL4EnsureDependencies hook in core/relinker/l4/src/GuestAbi.cpp):
// at that point the guest is running, so the type table at 0xA2C51A0 is
// certainly mapped and readable. Installing at module load would risk
// reading it before the main executable's data is live and would also pay
// the snapshot when the redirect is disabled.

#include "kernel/memory.h"

#include <l4/GuestAbi.hpp>
#include <l4/NativeDescriptorPacker.hpp>
#include <l4/Redirect.hpp>

#include <array>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <span>
#include <stdexcept>

namespace {

// Guest type tables used by both the packer (0x175FE50) and its validation
// helper (0x1764420). The index table is 0xB7 qwords (the helper accepts type
// <= 0xB6); the 10-byte entry table is indexed by raw & 0x3F.
constexpr std::uint64_t TypeIndexTableAddress = 0xA2C51A0;
constexpr std::uint64_t TypeEntryTableAddress = 0xA2C5760;
constexpr std::size_t TypeIndexCount = 0xB7;
constexpr std::size_t TypeEntryCount = 0x40;
constexpr std::size_t TypeEntryStride = 10;

std::array<std::uint64_t, TypeIndexCount> gTypeIndex{};
std::array<std::uint8_t, TypeEntryCount * TypeEntryStride> gTypeEntries{};
std::once_flag gInstall;
std::atomic<std::uint64_t> gExecutions{0};
std::atomic<std::uint64_t> gInstallFailures{0};

void ReadGuest(const std::uint64_t address, const std::span<std::byte> destination) {
    if (!Libs::LibKernel::Memory::TryReadBacking(address, destination.data(), destination.size()))
        throw std::runtime_error("L4: guest read failed");
}

void WriteGuest(const std::uint64_t address, const std::span<const std::byte> source) {
    if (!Libs::LibKernel::Memory::TryWriteBacking(address, source.data(), source.size()))
        throw std::runtime_error("L4: guest write failed");
}

std::uint64_t ReadField(const std::uint64_t address, const std::size_t bytes) {
    std::uint64_t value = 0;
    if (!Libs::LibKernel::Memory::TryReadBacking(address, &value, bytes)) return 0;
    return value;
}

// Throttled observability: the first four calls and then every 256th, so a
// long run stays greppable without flooding game.log.
void Observe(const std::uint64_t output, const std::uint64_t descriptor, const std::uint64_t result) {
    const std::uint64_t n = gExecutions.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n > 4 && (n % 256) != 0) return;
    const std::uint64_t field1 = ReadField(descriptor + 0x08u, 8);
    const auto type = static_cast<std::uint32_t>(field1 >> 32u);
    const auto field2 = static_cast<std::uint32_t>(ReadField(descriptor + 0x10u, 4));
    const auto stride = static_cast<std::uint32_t>(ReadField(descriptor + 0x14u, 4));
    const std::uint64_t size = ReadField(descriptor + 0x18u, 8);
    const auto flags = static_cast<std::uint8_t>(ReadField(descriptor + 0x24u, 1));
    const auto counts = L4::SnapshotCounts();
    std::fprintf(stderr,
                 "[kyty-l4] native descriptor packer executed n=%llu type=0x%x field2=0x%x stride=0x%x size=0x%llx flags=0x%x out=0x%llx result=0x%llx native_counter=%llu\n",
                 static_cast<unsigned long long>(n), type, field2, stride,
                 static_cast<unsigned long long>(size), flags,
                 static_cast<unsigned long long>(output), static_cast<unsigned long long>(result),
                 static_cast<unsigned long long>(counts.NativeEngineFunctionsExecuted));
    std::fflush(stderr);
}

}

// Strong, hidden definition of the weak hook declared by GuestAbi.cpp.
extern "C" void KytyL4EnsureDependencies() __attribute__((visibility("hidden")));

extern "C" void KytyL4EnsureDependencies() {
    std::call_once(gInstall, [] {
        try {
            ReadGuest(TypeIndexTableAddress, std::as_writable_bytes(std::span(gTypeIndex)));
            ReadGuest(TypeEntryTableAddress,
                      std::span<std::byte>(reinterpret_cast<std::byte*>(gTypeEntries.data()), gTypeEntries.size()));
            static const L4::RawDescriptorTypeTable table(
                std::span<const std::uint64_t>(gTypeIndex.data(), gTypeIndex.size()),
                std::span<const std::uint8_t>(gTypeEntries.data(), gTypeEntries.size()));
            L4::GuestAbiDependencies dependencies{};
            dependencies.Types = &table;
            dependencies.RangeCheck = L4::NativeDescriptorRangeCheck;
            dependencies.Memory = {ReadGuest, WriteGuest};
            dependencies.Observe = Observe;
            L4::InstallGuestAbiDependencies(dependencies);
            std::fprintf(stderr,
                         "[kyty-l4] dependencies installed type_table=0x%llx entries=0x%llx range_check=native guest_memory=backing\n",
                         static_cast<unsigned long long>(TypeIndexTableAddress),
                         static_cast<unsigned long long>(TypeEntryTableAddress));
            std::fflush(stderr);
        } catch (const std::exception& error) {
            const std::uint64_t n = gInstallFailures.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4 || (n % 256) == 0) {
                std::fprintf(stderr, "[kyty-l4] dependency install failed n=%llu: %s\n",
                             static_cast<unsigned long long>(n), error.what());
                std::fflush(stderr);
            }
            throw;
        }
    });
}
