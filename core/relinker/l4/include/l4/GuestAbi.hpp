// L4-BOOT2
// L4-RUNTIME2
// L4-RUNTIME3
// L4-RUNTIME4
// L4-RUNTIME5
#ifndef L4_GUESTABI_HPP
#define L4_GUESTABI_HPP

#include <l4/NativeDescriptorPacker.hpp>
#include <cstdint>
#include <span>

namespace L4 {

// Guest-ABI entry for the redirected descriptor packer (guest VA 0x175FE50).
//
// SysV x86-64 guest ABI: RDI = pointer to the 16-byte packed output (written
// only on success), RSI = pointer to the input descriptor struct, RAX = the
// guest return code. The descriptor layout is the overlapped one proven from
// the decompile:
//
//   +0x00 qword base      +0x08 qword field1  (+0x0C word type)
//   +0x10 dword field2    +0x14 dword stride  +0x18 qword size
//   +0x20 qword field4    (+0x24 byte flags)
//
// The entry is exported as the plain C name "KytyL4DescriptorPacker". The
// host module's post-build nid_patch step turns that export into its NID, and
// the relinker renames the repurposed guest import to the same name, so the
// dynamic loader binds the two by NID.
//
// L4-RUNTIME3: KYTY_L4_PROBE_DESC=1 enables throttled stderr probes that dump
// the raw 0x28 descriptor bytes at entry (before interpretation) and the 16
// output bytes before and after the native packer. Diagnostic only.
//
// L4-RUNTIME4: the entry probe also reports the caller continuation and the
// caller's stack context: `ret` is the return address pushed by the caller
// ([RSP] at entry), `ret_off` is that VA rebased to the relinker input space
// (ret - 0x400000, the fixed executable base), plus the entry RAX and the four
// stack qwords above the return address. This identifies the exact call site
// (see the caller table in docs/dev/experimental/L4_PROTOTYPE.md) and shows
// whether RSI is a real descriptor pointer or, as in the first in-game call, a
// code address.
//
// L4-RUNTIME5: the probe also reads the redirected entry itself: `entry6` is
// the six bytes at the entry (the applied patch, expected `ff 25 ...`) and
// `cont6` the six bytes at entry+6 (the first untouched guest instruction,
// i.e. the trampoline resume target). The entry address is published by the
// host module through SetRedirectedEntryAddress; with no address the fields
// print `unset`.
extern "C" std::uint64_t KytyL4DescriptorPacker(std::uint64_t output, std::uint64_t descriptor);

// Guest memory access used by the entry. The default performs a direct copy,
// which is valid while guest memory is mapped into the host address space;
// the host module should install the emulator's GuestMemory read/write (which
// also handles reserved/uncommitted pages) before enabling the redirect.
struct GuestMemoryOps {
    void (*Read)(std::uint64_t address, std::span<std::byte> destination);
    void (*Write)(std::uint64_t address, std::span<const std::byte> source);
};

GuestMemoryOps DefaultGuestMemoryOps();

// Optional observability hook installed by the host module (null in
// standalone tests). Called once per entry invocation with the raw guest
// arguments and the return code; the host module throttles its own logging.
using DescriptorObserver = void (*)(std::uint64_t output, std::uint64_t descriptor, std::uint64_t result);

struct GuestAbiDependencies {
    // Type table over the snapshot of the guest tables at 0xA2C51A0 /
    // 0xA2C5760. Null means the redirect is not wired yet and the entry fails
    // closed with DescriptorErrorUnavailable.
    const DescriptorTypeTable* Types = nullptr;
    DescriptorRangeCheck RangeCheck = NativeDescriptorRangeCheck;
    GuestMemoryOps Memory = DefaultGuestMemoryOps();
    DescriptorObserver Observe = nullptr;
};

// Returned by the guest-ABI entry when no type table is installed. It is an L4
// sentinel, not a code the guest function returns; a real redirect always
// installs the table.
inline constexpr std::uint64_t DescriptorErrorUnavailable = 0x8A6C0001u;

void InstallGuestAbiDependencies(const GuestAbiDependencies& dependencies);
GuestAbiDependencies CurrentGuestAbiDependencies();

// L4-RUNTIME2: fallback trampoline built by the host module from the
// displaced entry bytes the relinker preserves next to the redirected
// function. It replays those bytes and jumps back to the first untouched
// guest instruction. The runtime installs it before it reads any guest table.
//
// L4-RUNTIME3: the entry now falls back on *every* non-success result, not
// only on DescriptorErrorUnavailable. The guest at 0x175FE50 returns early on
// every error too (LAB_0135ffdb only checks the canary and returns the code
// without writing the output), but running the guest keeps its exact
// caller-visible register clobber set: the native C++ path clobbers a
// different volatile set than the small guest function, and a caller built
// with interprocedural register allocation can depend on that set. Before the
// jump the entry restores every SysV volatile register (RAX, RCX, RDX, RSI,
// RDI, R8-R11, XMM0-15), so the replay starts exactly like a normal call. Zero
// means "no trampoline" and keeps the documented fail-closed sentinel
// behaviour.
void SetFallbackTrampoline(std::uint64_t address);
std::uint64_t FallbackTrampoline();

// L4-RUNTIME5: the redirected guest entry VA (runtime space), published by the
// host module so the probe can dump the applied patch and the continuation.
// Zero means "not published"; the probe prints `unset` and reads nothing.
void SetRedirectedEntryAddress(std::uint64_t address);
std::uint64_t RedirectedEntryAddress();

// L4-RUNTIME5: KYTY_L4_FORCE_FALLBACK=1 makes the native implementation take
// the guest trampoline unconditionally, so an A/B run can isolate trampoline
// execution and the appended import from the native packer and its dependency
// install. Read once; cached for the process lifetime.
bool ForceFallbackEnabled();

}

#endif
