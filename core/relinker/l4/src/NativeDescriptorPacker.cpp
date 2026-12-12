// L4-BOOT
// L4-BOOT2
// L4-RUNTIME3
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

namespace {

// The guest helper at 0x1764420 rejects a type when the bit
// `1 << (table[type] & 63)` is absent from the mask selected by one of the
// four 3-bit groups of field2 (bits 0..2, 3..5, 6..8, 9..11). Groups other
// than 5/6/7 select no mask and accept every type.
std::uint64_t Field2ClassMask(const std::uint32_t group) {
    switch (group & 7u) {
    case 5u: return 0x079403BF800F7FE8ull;
    case 6u: return 0x0400033F800F77C0ull;
    case 7u: return 0x000238800E5700ull;
    default: return 0;
    }
}

}

std::uint64_t NativeDescriptorRangeCheck(const DescriptorTypeTable& types, const std::uint32_t type, const std::int32_t field2) {
    if (type > 0xB6u) return DescriptorErrorRangeType;
    const std::uint32_t raw = types.Lookup(static_cast<std::uint16_t>(type)).Raw;
    if (raw > 0x3Cu) return DescriptorErrorRangeRaw;
    const std::uint64_t bit = std::uint64_t{1} << (raw & 0x3Fu);
    const auto value = static_cast<std::uint32_t>(field2);
    for (const unsigned shift : {0u, 3u, 6u, 9u}) {
        const std::uint64_t mask = Field2ClassMask(value >> shift);
        if (mask != 0u && (bit & mask) == 0u) return DescriptorErrorRangeMask;
    }
    return DescriptorOk;
}

std::uint64_t NativeDescriptorPacker(
    const DescriptorFields& descriptor,
    PackedDescriptor& output,
    const DescriptorTypeTable& types,
    const DescriptorRangeCheck rangeCheck) {
    NoteNativeEngineFunctionExecuted();
    // L4-RUNTIME3: the guest reads a full dword at RSI+0x0C and compares it
    // zero-extended against 0x4D (`mov ebx, dword ptr [rsi+0xc];
    // cmp rbx, 0x4d; ja LAB_0135ffdb`). Type is uint32_t for exactly that
    // reason; the 16-bit view would accept 0x10000|small values the guest
    // rejects. Every failure here leaves the output untouched, matching the
    // guest's LAB_0135ffdb (canary check, then return the code).
    if (descriptor.Type > 0x4Du) return DescriptorErrorType;

    const auto typeInfo = types.Lookup(static_cast<std::uint16_t>(descriptor.Type));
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

    // The guest passes (local output, type, field2) to 0x1764420. The local
    // output is discarded, so only the validation result is observable.
    const std::uint64_t checked = rangeCheck(types, descriptor.Type, static_cast<std::int32_t>(descriptor.Field2));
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
