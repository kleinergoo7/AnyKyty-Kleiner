#ifndef CODEGEN_X86_DECODEDINSTRUCTION_HPP
#define CODEGEN_X86_DECODEDINSTRUCTION_HPP

#include <codegen/x86/X64OpcodeConstants.hpp>
#include <array>
#include <cstdint>
#include <cstddef>

namespace Codegen {

namespace Detail {

inline constexpr std::uint8_t kPrefixOther = 1 << 0;
inline constexpr std::uint8_t kPrefixOperandSize = 1 << 1;
inline constexpr std::uint8_t kPrefixRepne = 1 << 2;
inline constexpr std::uint8_t kPrefixRep = 1 << 3;
inline constexpr std::uint8_t kPrefixModeMask = kPrefixOperandSize | kPrefixRepne | kPrefixRep;

inline constexpr std::array<std::uint8_t, 256> kPrefixFlags = [] {
    using namespace X64OpcodeConstants;
    std::array<std::uint8_t, 256> table{};
    for (std::uint16_t b = RexMin; b <= RexMax; ++b) table[b] = kPrefixOther;
    table[PrefixLock] = kPrefixOther;
    table[PrefixSegCs] = kPrefixOther;
    table[PrefixSegSs] = kPrefixOther;
    table[PrefixSegDs] = kPrefixOther;
    table[PrefixSegEs] = kPrefixOther;
    table[PrefixSegFs] = kPrefixOther;
    table[PrefixSegGs] = kPrefixOther;
    table[PrefixAddressSize] = kPrefixOther;
    table[PrefixOperandSize] = kPrefixOperandSize;
    table[PrefixRepne] = kPrefixRepne;
    table[PrefixRep] = kPrefixRep;
    return table;
}();

}

struct DecodedInstruction {
    const std::uint8_t* Data;
    std::size_t Length;

    [[nodiscard]] std::size_t OpcodeOffset() const;
    [[nodiscard]] bool IsShaNi() const;
    [[nodiscard]] bool IsSha256() const;
    [[nodiscard]] bool IsSha1() const;
    [[nodiscard]] bool IsExtrq() const;
    [[nodiscard]] bool IsInsertq() const;
    [[nodiscard]] bool IsMonitorx() const;
    [[nodiscard]] bool IsMwaitx() const;
    [[nodiscard]] bool IsClzero() const;
    [[nodiscard]] bool IsRdpru() const;
    [[nodiscard]] bool IsMcommit() const;
    [[nodiscard]] bool IsMovntss() const;
    [[nodiscard]] bool IsMovntsd() const;
    [[nodiscard]] bool IsRdseed() const;
    [[nodiscard]] bool IsRdpid() const;
    [[nodiscard]] bool IsRdtscp() const;
    [[nodiscard]] bool IsClwb() const;
    [[nodiscard]] bool IsClflush() const;
    [[nodiscard]] bool IsClflushopt() const;
    [[nodiscard]] bool IsXsaveopt() const;

private:
    struct PrefixScan {
        std::size_t Offset;
        std::uint8_t Flags;
    };

    [[nodiscard]] PrefixScan _scanPrefixes() const {
        std::size_t pos = 0;
        std::uint8_t flags = 0;
        while (pos < Length) {
            const std::uint8_t flag = Detail::kPrefixFlags[Data[pos]];
            if (flag == 0) break;
            flags |= flag;
            ++pos;
        }
        return {pos, flags};
    }

    [[nodiscard]] bool _isTwoByteExact(std::uint8_t expectedMode, std::uint8_t secondByte) const {
        const auto [pos, flags] = _scanPrefixes();
        if ((flags & Detail::kPrefixModeMask) != expectedMode || pos + 1 >= Length) return false;
        return Data[pos] == X64OpcodeConstants::TwoByteOpcodeEscape && Data[pos + 1] == secondByte;
    }

    [[nodiscard]] bool _isTwoByteModMaskMatch(std::uint8_t expectedMode, std::uint8_t optionA, std::uint8_t optionB) const {
        const auto [pos, flags] = _scanPrefixes();
        if ((flags & Detail::kPrefixModeMask) != expectedMode || pos + 1 >= Length) return false;
        return Data[pos] == X64OpcodeConstants::TwoByteOpcodeEscape && (Data[pos + 1] == optionA || Data[pos + 1] == optionB);
    }

    [[nodiscard]] bool _isTwoByteGrp7(std::uint8_t expectedMode, std::uint8_t thirdByte) const {
        const auto [pos, flags] = _scanPrefixes();
        if ((flags & Detail::kPrefixModeMask) != expectedMode || pos + 2 >= Length) return false;
        return Data[pos] == X64OpcodeConstants::TwoByteOpcodeEscape && Data[pos + 1] == X64OpcodeConstants::TwoByteGrp7 && Data[pos + 2] == thirdByte;
    }

    [[nodiscard]] bool _isTwoByteGrp15(std::uint8_t expectedMode, std::uint8_t expectedReg) const {
        const auto [pos, flags] = _scanPrefixes();
        if ((flags & Detail::kPrefixModeMask) != expectedMode || pos + 2 >= Length) return false;
        const auto modrm = Data[pos + 2];
        return Data[pos] == X64OpcodeConstants::TwoByteOpcodeEscape && Data[pos + 1] == X64OpcodeConstants::TwoByteGrp15 &&
               ((modrm >> X64OpcodeConstants::ModRmModShift) & X64OpcodeConstants::ModRmModMask) != X64OpcodeConstants::ModRmModRegister &&
               ((modrm >> X64OpcodeConstants::ModRmRegShift) & X64OpcodeConstants::ModRmRegMask) == expectedReg;
    }

    [[nodiscard]] std::size_t _skipPrefixesAndRex(bool* outHasOperandSizePrefix, bool* outHasRepnePrefix, bool* outHasRepPrefix) const;
};

}

#endif
