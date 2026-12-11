// L4-BOOT
// L4-BOOT2
#include <l4/NativeDescriptorPacker.hpp>
#include <l4/Redirect.hpp>
#include <algorithm>
#include <stdexcept>

namespace L4 {

RawDescriptorTypeTable::RawDescriptorTypeTable(const std::span<const std::uint64_t> typeIndex, const std::span<const std::uint8_t> entries)
    : typeIndex_(typeIndex), entries_(entries) {}

DescriptorTypeInfo RawDescriptorTypeTable::Lookup(const std::uint16_t type) const {
    if (type >= typeIndex_.size()) throw std::invalid_argument("descriptor type outside the type-index table");
    const auto raw = static_cast<std::uint32_t>(typeIndex_[type]);
    if (raw >= 0x3du) return {raw, 0};
    const std::size_t index = raw & 0x3fu;
    if (index * 10u + 4u > entries_.size()) throw std::invalid_argument("descriptor type entry outside the type table");
    const auto derived = static_cast<std::uint32_t>(entries_[index * 10u + 3u]) << (entries_[index * 10u] & 0x1fu);
    return {raw, derived};
}

std::uint64_t NativeDescriptorRangeCheck(const std::uint64_t lastByte, const std::int32_t field2) {
    (void)lastByte;
    (void)field2;
    return DescriptorOk;
}

std::uint64_t NativeDescriptorPacker(
    const DescriptorFields& descriptor,
    PackedDescriptor& output,
    const DescriptorTypeTable& types,
    const DescriptorRangeCheck rangeCheck) {
    NoteNativeEngineFunctionExecuted();
    if (descriptor.Type > 0x4Du) return DescriptorErrorType;

    const auto typeInfo = types.Lookup(descriptor.Type);
    std::uint32_t derived = typeInfo.Raw;
    std::uint32_t strideGate = 0;
    const std::uint64_t size = descriptor.Size;
    if (derived < 0x3du) {
        derived = typeInfo.Derived;
        strideGate = std::min<std::uint32_t>(4u, derived);
        if (size < strideGate) return DescriptorErrorAlignment;
    } else {
        derived = 0;
        strideGate = 0;
    }

    const std::uint32_t stride = descriptor.Stride;
    if ((((strideGate - 1u) & stride) != 0u) ||
        ((stride != 0u && (descriptor.Flags & 4u) == 0u) && stride < derived) ||
        (stride == 0u && static_cast<std::int32_t>(descriptor.Field4) == 0 && derived != static_cast<std::uint32_t>(descriptor.Field1)))
        return DescriptorErrorStride;

    const std::uint64_t base = descriptor.Base;
    bool checkAlignment = true;
    if ((descriptor.Flags & 2u) == 0u) {
        if (base == 0u) return DescriptorErrorNullBase;
    } else if (base == 0u) {
        checkAlignment = false;
    }
    if (checkAlignment && (((size - 1u) & base) != 0u)) return DescriptorErrorAlignment;

    // Same range length the guest decompile passes to 0x1764420: size-1 normally,
    // but size when flags bit 1 is set and base is zero (alignment was skipped).
    const std::uint64_t rangeSize = (checkAlignment || base != 0u) ? size - 1u : size;
    const std::uint64_t checked = rangeCheck(rangeSize, static_cast<std::int32_t>(descriptor.Field2));
    if (static_cast<std::int32_t>(checked) != 0) return checked;

    output = {};
    output.Word2 = static_cast<std::uint32_t>(descriptor.Field1);
    output.Word3 = (static_cast<std::uint32_t>(descriptor.Type) << 12u) |
                   (static_cast<std::uint32_t>(descriptor.Field2) & 0xFFFu) |
                   ((static_cast<std::uint32_t>(descriptor.Field4) & 3u) << 28u);
    output.Word0 = static_cast<std::uint32_t>(base);
    output.Word1 = static_cast<std::uint32_t>(static_cast<std::uint16_t>(base >> 32u)) |
                   ((stride & 0x3FFFu) << 16u);
    if ((descriptor.Flags & 1u) != 0u) {
        output.Word1 |= 0x80000000u;
        output.Word3 |= 0x00E00000u;
    }
    return DescriptorOk;
}

void NativeDefaultNoopCallback(void* argument) {
    (void)argument;
    NoteNativeEngineFunctionExecuted();
}

}
