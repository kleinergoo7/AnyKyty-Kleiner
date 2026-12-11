// L4-BOOT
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

struct DescriptorFields {
    std::uint64_t Base;
    std::uint64_t Field1;
    std::uint64_t Field2;
    std::uint32_t Stride;
    std::uint64_t Size;
    std::uint64_t Field4;
    std::uint8_t Flags;
    std::uint16_t Type;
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

using DescriptorRangeCheck = std::uint64_t (*)(std::uint64_t lastByte, std::int32_t field2);

std::uint64_t NativeDescriptorRangeCheck(std::uint64_t lastByte, std::int32_t field2);

std::uint64_t NativeDescriptorPacker(
    const DescriptorFields& descriptor,
    PackedDescriptor& output,
    const DescriptorTypeTable& types,
    DescriptorRangeCheck rangeCheck);

void NativeDefaultNoopCallback(void* argument);

}

#endif
