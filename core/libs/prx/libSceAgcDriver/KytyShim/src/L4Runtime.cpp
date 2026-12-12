// L4-RUNTIME
// L4-RUNTIME2
// L4-RUNTIME3
// L4-RUNTIME5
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
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace {

// Guest type tables used by both the packer (0x175FE50) and its validation
// helper (0x1764420). The index table is 0xB7 qwords (the helper accepts type
// <= 0xB6); the 10-byte entry table is indexed by raw & 0x3F.
//
// These are runtime (fixed-base Linux output) VAs: the relinker rebases the
// eboot by its 0x400000 fixed base, and the database/Ghidra addresses are
// already in that rebased space. The L4 redirect table in
// core/relinker/l4/src/Redirect.cpp instead stores the *input* VA, because the
// relinker plans against the unrebased eboot.
constexpr std::uint64_t TypeIndexTableAddress = 0xA2C51A0;
constexpr std::uint64_t TypeEntryTableAddress = 0xA2C5760;
constexpr std::size_t TypeIndexCount = 0xB7;
constexpr std::size_t TypeEntryCount = 0x40;
constexpr std::size_t TypeEntryStride = 10;

// L4-RUNTIME2: the redirected entry in the same runtime VA space. The
// relinker patches it to `FF 25 disp32` (jump through the appended import
// GOT slot) and preserves the displaced entry bytes right after the function
// range as 'L', <length>, <bytes>.
constexpr std::uint64_t DescriptorPackerAddress = 0x175FE50;
// Contract size of the packer (the L4 redirect table records the same value).
constexpr std::uint64_t DescriptorPackerSize = 424;
constexpr std::size_t DisplacedEntryBytes = 6;
constexpr std::size_t FallbackPayloadBytes = 2 + DisplacedEntryBytes;

std::array<std::uint64_t, TypeIndexCount> gTypeIndex{};
std::array<std::uint8_t, TypeEntryCount * TypeEntryStride> gTypeEntries{};
std::once_flag gInstall;
// L4-RUNTIME3 counter semantics:
//   gExecutions   all native entry invocations that reached the observer
//                 (printed as the per-line n= and equal to native_counter for
//                 every invocation that reached the native packer),
//   gSuccesses    invocations whose native result was DescriptorOk,
//   gFallbacks    invocations that jumped to the guest trampoline.
std::atomic<std::uint64_t> gExecutions{0};
std::atomic<std::uint64_t> gSuccesses{0};
std::atomic<std::uint64_t> gFallbacks{0};
std::atomic<std::uint64_t> gInstallFailures{0};

// L4-RUNTIME2: read through the guest's own mapping when it is fully mapped.
// TryReadBacking only serves ranges tracked by the libkernel backing tables
// (MemoryBacking.cpp TryReadBacking -> Shim::IsBacked); the statically loaded
// main executable image (where the type tables live) is mapped by the host
// loader and has no backing entry, so TryReadBacking refuses it even though
// the VA is readable. IsFullyMapped also accepts unreported but readable
// mappings (MemoryBacking.cpp IsFullyMapped -> MappedPrefix probe). The direct
// copy is the same TOCTOU-bounded access the PM4 walkers already use after
// IsFullyMapped (EntryGpu.cpp:2113/2622).
bool TryReadGuest(const std::uint64_t address, void* data, const std::size_t size) {
    if (size == 0) return true;
    if (Libs::LibKernel::Memory::IsFullyMapped(address, size)) {
        std::memcpy(data, reinterpret_cast<const void*>(address), size);
        return true;
    }
    return Libs::LibKernel::Memory::TryReadBacking(address, data, size);
}

// Writes keep the backing path first (it carries the emulator's write
// bookkeeping); the direct copy only serves ranges the backing tables do not
// track but that are nonetheless fully mapped.
bool TryWriteGuest(const std::uint64_t address, const void* data, const std::size_t size) {
    if (size == 0) return true;
    if (Libs::LibKernel::Memory::TryWriteBacking(address, data, size)) return true;
    if (Libs::LibKernel::Memory::IsFullyMapped(address, size)) {
        std::memcpy(reinterpret_cast<void*>(address), data, size);
        return true;
    }
    return false;
}

void ReadGuest(const std::uint64_t address, const std::span<std::byte> destination) {
    if (!TryReadGuest(address, destination.data(), destination.size()))
        throw std::runtime_error("L4: guest read failed");
}

void WriteGuest(const std::uint64_t address, const std::span<const std::byte> source) {
    if (!TryWriteGuest(address, source.data(), source.size()))
        throw std::runtime_error("L4: guest write failed");
}

std::uint64_t ReadField(const std::uint64_t address, const std::size_t bytes) {
    std::uint64_t value = 0;
    if (!TryReadGuest(address, &value, bytes)) return 0;
    return value;
}

// L4-RUNTIME5: hex dump for the trampoline audit line.
std::string HexBytes(const std::span<const std::uint8_t> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const std::uint8_t byte : bytes) {
        text.push_back(digits[(byte >> 4u) & 0xFu]);
        text.push_back(digits[byte & 0xFu]);
    }
    return text;
}

// L4-RUNTIME2: build an executable fallback stub. It replays the displaced
// entry bytes and jumps to the first untouched guest instruction. The jump
// back is absolute (indirect through a literal) because the stub lives in a
// host allocation far outside rel32 range of the guest image.
std::uint64_t BuildFallbackTrampoline(const std::uint64_t entry, const std::uint8_t* displaced, const std::size_t count) {
#if defined(_WIN32)
    auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (page == nullptr) return 0;
#else
    auto* page = static_cast<std::uint8_t*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (page == MAP_FAILED) return 0;
#endif
    std::size_t at = 0;
    std::memcpy(page + at, displaced, count);
    at += count;
    // jmp qword ptr [rip+0]; <absolute entry+count>
    page[at++] = 0xFF;
    page[at++] = 0x25;
    page[at++] = 0x00;
    page[at++] = 0x00;
    page[at++] = 0x00;
    page[at++] = 0x00;
    const std::uint64_t resume = entry + count;
    std::memcpy(page + at, &resume, sizeof(resume));
#if defined(_WIN32)
    DWORD old = 0;
    if (!VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old)) return 0;
#else
    if (mprotect(page, 4096, PROT_READ | PROT_EXEC) != 0) return 0;
#endif
    return reinterpret_cast<std::uint64_t>(page);
}

// L4-RUNTIME2: discover the displaced entry bytes preserved by the relinker
// right after the function range ('L', <length>, <bytes>) and turn them into
// an executable trampoline. Anything unexpected means "no fallback"; the
// entry then keeps the documented fail-closed sentinel.
std::uint64_t DiscoverFallbackTrampoline() {
    std::array<std::byte, FallbackPayloadBytes> payload{};
    if (!TryReadGuest(DescriptorPackerAddress + DescriptorPackerSize, payload.data(), payload.size())) return 0;
    if (payload[0] != std::byte{'L'}) return 0;
    const auto count = static_cast<std::size_t>(payload[1]);
    if (count != DisplacedEntryBytes) return 0;
    std::uint8_t displaced[8]{};
    std::memcpy(displaced, payload.data() + 2, count);
    const std::uint64_t trampoline = BuildFallbackTrampoline(DescriptorPackerAddress, displaced, count);
    // L4-RUNTIME5: audit the generated stub once. payload is the preserved
    // 'L',<length>,<displaced bytes>; resume is the first untouched guest
    // instruction; page is the executable stub itself (displaced bytes, the
    // absolute jump and the resume literal).
    const std::uint64_t resume = DescriptorPackerAddress + count;
    if (trampoline != 0) {
        const auto page = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(trampoline), 16);
        std::fprintf(stderr, "[kyty-l4] trampoline resume=0x%llx payload=%s page=%s\n",
                     static_cast<unsigned long long>(resume),
                     HexBytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size())).c_str(),
                     HexBytes(page).c_str());
        std::fflush(stderr);
    }
    return trampoline;
}

// Throttled observability: the first four calls and then every 256th, so a
// long run stays greppable without flooding game.log. L4-RUNTIME3 adds a
// separate fallback line that reports the reason (the native result code) and
// the running success/fallback counts.
void Observe(const std::uint64_t output, const std::uint64_t descriptor, const std::uint64_t result) {
    const std::uint64_t n = gExecutions.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool ok = result == L4::DescriptorOk;
    if (ok) gSuccesses.fetch_add(1, std::memory_order_relaxed);
    if (!ok && L4::FallbackTrampoline() != 0) {
        const std::uint64_t f = gFallbacks.fetch_add(1, std::memory_order_relaxed) + 1;
        if (f <= 4 || (f % 256) == 0) {
            std::fprintf(stderr,
                         "[kyty-l4] fallback reason=0x%08x n=%llu fallback_n=%llu success_n=%llu\n",
                         static_cast<unsigned>(result & 0xffffffffu),
                         static_cast<unsigned long long>(n),
                         static_cast<unsigned long long>(f),
                         static_cast<unsigned long long>(gSuccesses.load(std::memory_order_relaxed)));
            std::fflush(stderr);
        }
    }
    if (n > 4 && (n % 256) != 0) return;
    const std::uint64_t field1 = ReadField(descriptor + 0x08u, 8);
    const auto type = static_cast<std::uint32_t>(field1 >> 32u);
    const auto field2 = static_cast<std::uint32_t>(ReadField(descriptor + 0x10u, 4));
    const auto stride = static_cast<std::uint32_t>(ReadField(descriptor + 0x14u, 4));
    const std::uint64_t size = ReadField(descriptor + 0x18u, 8);
    const auto flags = static_cast<std::uint8_t>(ReadField(descriptor + 0x24u, 1));
    const auto counts = L4::SnapshotCounts();
    std::fprintf(stderr,
                 "[kyty-l4] native descriptor packer executed n=%llu type=0x%x field2=0x%x stride=0x%x size=0x%llx flags=0x%x out=0x%llx result=0x%llx native_counter=%llu fallback_counter=%llu success_counter=%llu\n",
                 static_cast<unsigned long long>(n), type, field2, stride,
                 static_cast<unsigned long long>(size), flags,
                 static_cast<unsigned long long>(output), static_cast<unsigned long long>(result),
                 static_cast<unsigned long long>(counts.NativeEngineFunctionsExecuted),
                 static_cast<unsigned long long>(gFallbacks.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(gSuccesses.load(std::memory_order_relaxed)));
    std::fflush(stderr);
}

}

// Strong, hidden definition of the weak hook declared by GuestAbi.cpp.
extern "C" void KytyL4EnsureDependencies() __attribute__((visibility("hidden")));

extern "C" void KytyL4EnsureDependencies() {
    // L4-RUNTIME5: the probe needs the entry VA in every mode, including
    // force-fallback (where the dependency struct stays zeroed).
    L4::SetRedirectedEntryAddress(DescriptorPackerAddress);
    std::call_once(gInstall, [] {
        // L4-RUNTIME5: force-fallback A/B. Skip ALL dependency install work:
        // no type-table read, no adapters, no InstallGuestAbiDependencies, so
        // the dependency struct stays zeroed and the native packer cannot run.
        // The trampoline is still discovered and published, because the forced
        // fallback needs a valid jump target; it is not a dependency.
        if (L4::ForceFallbackEnabled()) {
            const std::uint64_t fallback = DiscoverFallbackTrampoline();
            L4::SetFallbackTrampoline(fallback);
            std::fprintf(stderr, "[kyty-l4] force fallback: dependencies skipped trampoline=0x%llx\n",
                         static_cast<unsigned long long>(fallback));
            std::fflush(stderr);
            return;
        }
        // Publish the fallback first: even when the table read below throws,
        // the entry can replay the original guest code instead of returning a
        // sentinel its callers ignore.
        const std::uint64_t fallback = DiscoverFallbackTrampoline();
        L4::SetFallbackTrampoline(fallback);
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
                         "[kyty-l4] dependencies installed type_table=0x%llx entries=0x%llx range_check=native guest_memory=direct/backing fallback=0x%llx\n",
                         static_cast<unsigned long long>(TypeIndexTableAddress),
                         static_cast<unsigned long long>(TypeEntryTableAddress),
                         static_cast<unsigned long long>(fallback));
            std::fflush(stderr);
        } catch (const std::exception& error) {
            const std::uint64_t n = gInstallFailures.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4 || (n % 256) == 0) {
                std::fprintf(stderr, "[kyty-l4] dependency install failed n=%llu: %s (fallback=0x%llx)\n",
                             static_cast<unsigned long long>(n), error.what(),
                             static_cast<unsigned long long>(fallback));
                std::fflush(stderr);
            }
            throw;
        }
    });
}
