// L4-BOOT
// L4-RUNTIME3
#ifndef L4_NATIVEDESCRIPTORPACKER_HPP
#define L4_NATIVEDESCRIPTORPACKER_HPP

#include <cstdint>
#include <span>

namespace L4 {

inline constexpr std::uint64_t DescriptorOk = 0;
inline constexpr std::uint64_t DescriptorErrorType = 0x8A6C0010u;
inline constexpr std::uint64_t DescriptorErrorAlignment = 0x8A6C0002u;
inline constexpr std::uint64_t DescriptorErrorNullBase = 0x8A6C000Au;
inline constexpr std::uint64_t DescriptorErrorStride = 0x8A6C002Eu;
// Return codes of the guest helper at 0x1764420 (read from its disassembly).
inline constexpr std::uint64_t DescriptorErrorRangeType = 0x8A6C001Bu;
inline constexpr std::uint64_t DescriptorErrorRangeRaw = 0x8A6C001Cu;
inline constexpr std::uint64_t DescriptorErrorRangeMask = 0x8A6C0011u;

struct DescriptorFields {
    std::uint64_t Base;
    std::uint64_t Field1;
    std::uint64_t Field2;
    std::uint32_t Stride;
    std::uint64_t Size;
    std::uint64_t Field4;
    std::uint8_t Flags;
    // The guest reads a full dword at +0x0C (`mov ebx, dword ptr [rsi+0xc]`),
    // so the field is 32-bit even though values above 0x4D are rejected.
    std::uint32_t Type;
};

struct PackedDescriptor {
    std::uint32_t Word0;
    std::uint32_t Word1;
    std::uint32_t Word2;
    std::uint32_t Word3;
};

struct DescriptorTypeInfo {
    std::uint32_t Raw;
    std::uint32_t Derived;
};

struct DescriptorTypeTable {
    virtual ~DescriptorTypeTable() = default;
    virtual DescriptorTypeInfo Lookup(std::uint16_t type) const = 0;
};

struct RawDescriptorTypeTable final : DescriptorTypeTable {
    RawDescriptorTypeTable(std::span<const std::uint64_t> typeIndex, std::span<const std::uint8_t> entries);
    DescriptorTypeInfo Lookup(std::uint16_t type) const override;
private:
    std::span<const std::uint64_t> typeIndex_;
    std::span<const std::uint8_t> entries_;
};

// Mirrors the guest helper at 0x1764420 (called from the packer as
// `check(&local, type, field2)`; the local write is discarded by the packer).
// It validates the descriptor type against the field2 class masks using the
// guest's own type-index table at 0xA2C51A0, so the table must be the same
// one the packer's type lookup uses.
using DescriptorRangeCheck = std::uint64_t (*)(const DescriptorTypeTable& types, std::uint32_t type, std::int32_t field2);

std::uint64_t NativeDescriptorRangeCheck(const DescriptorTypeTable& types, std::uint32_t type, std::int32_t field2);

std::uint64_t NativeDescriptorPacker(
    const DescriptorFields& descriptor,
    PackedDescriptor& output,
    const DescriptorTypeTable& types,
    DescriptorRangeCheck rangeCheck);

void NativeDefaultNoopCallback(void* argument);

}

#endif
