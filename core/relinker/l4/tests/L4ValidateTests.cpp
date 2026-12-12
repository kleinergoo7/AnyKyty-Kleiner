// ACCEL-L4-VALIDATE
// Host-only ABI/correctness fixtures for the L4 descriptor packer.
//
// Scope (see docs/dev/L4_VALIDATION.md):
//   (a) NativeDescriptorPacker output byte-compared against an independent
//       reference model of the documented guest semantics, over a matrix of
//       synthetic descriptors (success + every documented error path:
//       type gate 0x8A6C0010, alignment 0x8A6C0002, null base 0x8A6C000A,
//       stride 0x8A6C002E, range type 0x8A6C001B, range raw 0x8A6C001C,
//       range mask 0x8A6C0011, unavailable sentinel 0x8A6C0001).
//   (b) Volatile-register preservation (RAX, RCX, RDX, RSI, RDI, R8-R11,
//       XMM0-15, callee-saved RBX/RBP/R12-R15, RSP balance) across the
//       native-success, native-error and entry+fallback-trampoline paths.
//       This is the run-6822 lesson: the guest preserves most volatile
//       registers on its early error paths, so the entry must restore the
//       exact entry state before replaying the guest.
//   (c) Error->fallback equivalence: for every matrix case the result
//       through the redirected entry with a synthetic-guest trampoline
//       (return code + 16 output bytes) equals a direct synthetic-guest
//       call; on success the trampoline must not run at all.
//   (d) Out-buffer untouched-on-error: every error path leaves the caller
//       output (PackedDescriptor at packer level, 16 bytes at GuestAbi
//       level) byte-identical to its pre-call sentinel (the out16 lesson:
//       several callers discard RAX and consume the output).
//
// All descriptors are deterministic synthetic values constructed here; no
// proprietary/guest bytes are used. The reference model is re-derived from
// the documented guest semantics in l4/include (descriptor layout, error
// codes, field2 class-mask shape); the four class-mask constants of the
// guest helper at 0x1764420 are taken from the in-tree documentation in
// NativeDescriptorPacker.cpp (Field2ClassMask), which is the only in-repo
// source for them.
//
// Cases where the production byte-mask idioms ((gate-1)&stride,
// (size-1)&base) diverge from the mathematical intent, and the audit
// §5.1(e) residual (YMM upper / MXCSR / x87 state not restored), are
// reported as KNOWN-DEFECT probes: printed with input/expected/actual and
// counted separately, but not counted as failures. Production code is not
// changed by this TU.
//
// Ordering constraint: KYTY_L4_TEST_IMPORT_ONLY and KYTY_L4_FORCE_FALLBACK
// are read once per process (cached statics in Redirect.cpp / GuestAbi.cpp),
// so they cannot be toggled mid-process. main() selects the phase set by
// argv: no args = all default-env phases; `import-only` and
// `force-fallback` run only their phase in a fresh process whose
// environment the ctest ENVIRONMENT property presets.
//
// This TU is registered by the ACCEL-L4-VALIDATE block at EOF of
// core/relinker/CMakeLists.txt as target `l4_validate_tests` (ctest names
// `l4_validate`, `l4_validate_import_only`, `l4_validate_force_fallback`),
// compiled together with Redirect.cpp, NativeDescriptorPacker.cpp and
// GuestAbi.cpp like l4_standalone_tests.

#include <l4/GuestAbi.hpp>
#include <l4/NativeDescriptorPacker.hpp>
#include <l4/Redirect.hpp>

#include <array>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(__x86_64__) && !defined(_WIN32)
#include <unistd.h>
#endif

// ---------------------------------------------------------------------------
// ACCEL-L4-VALIDATE: naked-asm harness state. Plain C names so the naked
// callers/trampolines below can reference them from inline assembly.
// ---------------------------------------------------------------------------
extern "C" {
// Volatile + callee-saved sentinels loaded by CallPackerAllSentinels.
std::uint64_t gValSentRspEntry = 0;
std::uint64_t gValSentRspExit = 0;
std::uint64_t gAfterRax = 0;
std::uint64_t gAfterRcx = 0;
std::uint64_t gAfterRdx = 0;
std::uint64_t gAfterRsi = 0;
std::uint64_t gAfterRdi = 0;
std::uint64_t gAfterR8 = 0;
std::uint64_t gAfterR9 = 0;
std::uint64_t gAfterR10 = 0;
std::uint64_t gAfterR11 = 0;
std::uint64_t gAfterRbx = 0;
std::uint64_t gAfterRbp = 0;
std::uint64_t gAfterR12 = 0;
std::uint64_t gAfterR13 = 0;
std::uint64_t gAfterR14 = 0;
std::uint64_t gAfterR15 = 0;
alignas(16) std::uint8_t gAfterXmmData[256] = {};
// Registers recorded by the synthetic-guest trampolines at replay entry.
std::uint64_t gTrampRax = 0;
std::uint64_t gTrampRcx = 0;
std::uint64_t gTrampRdx = 0;
std::uint64_t gTrampRsi = 0;
std::uint64_t gTrampRdi = 0;
std::uint64_t gTrampR8 = 0;
std::uint64_t gTrampR9 = 0;
std::uint64_t gTrampR10 = 0;
std::uint64_t gTrampR11 = 0;
std::uint64_t gTrampRbx = 0;
std::uint64_t gTrampRbp = 0;
std::uint64_t gTrampR12 = 0;
std::uint64_t gTrampR13 = 0;
std::uint64_t gTrampR14 = 0;
std::uint64_t gTrampR15 = 0;
std::uint64_t gTrampRsp = 0;
alignas(16) std::uint8_t gTrampXmmData[256] = {};
alignas(32) std::uint64_t gAfterYmm0[4] = {};
alignas(32) std::uint64_t gAfterYmm1[4] = {};
alignas(32) std::uint64_t gTrampYmm0[4] = {};
alignas(32) std::uint64_t gTrampYmm1[4] = {};
std::uint32_t gMxcsrBefore = 0;
std::uint32_t gMxcsrAfter = 0;
std::uint32_t gMxcsrCustom = 0x5F80u; // masks + round-down (bits 13-14 = 10b)
std::uint16_t gX87CwBefore = 0;
std::uint16_t gX87CwAfter = 0;
std::uint16_t gX87CwCustom = 0x033F; // distinct non-default control word
std::uint64_t gSynGuestCalls = 0;
}

// Sentinel constants. The GP values are duplicated as immediates in the
// naked caller below; keep them in sync.
namespace {
constexpr std::uint64_t kSentRax = 0x5A00000000000001ull;
constexpr std::uint64_t kSentRcx = 0x5A00000000000002ull;
constexpr std::uint64_t kSentRdx = 0x5A00000000000003ull;
constexpr std::uint64_t kSentR8 = 0x5A00000000000008ull;
constexpr std::uint64_t kSentR9 = 0x5A00000000000009ull;
constexpr std::uint64_t kSentR10 = 0x5A0000000000000Aull;
constexpr std::uint64_t kSentR11 = 0x5A0000000000000Bull;
constexpr std::uint64_t kSentRbx = 0xB10000000000000Bull;
constexpr std::uint64_t kSentRbp = 0xB10000000000000Dull;
constexpr std::uint64_t kSentR12 = 0xC100000000000012ull;
constexpr std::uint64_t kSentR13 = 0xC100000000000013ull;
constexpr std::uint64_t kSentR14 = 0xC100000000000014ull;
constexpr std::uint64_t kSentR15 = 0xC100000000000015ull;
constexpr std::uint64_t kMinimalGuestResult = 0x1234ull;

constexpr std::array<std::uint64_t, 32> MakeXmmSentinels() {
    std::array<std::uint64_t, 32> values{};
    for (int i = 0; i < 16; ++i) {
        values[2 * i] = 0xA000000000000000ull | (static_cast<std::uint64_t>(i + 1) << 8) | static_cast<std::uint64_t>(i);
        values[2 * i + 1] = 0xB000000000000000ull | (static_cast<std::uint64_t>(i + 1) << 8) | static_cast<std::uint64_t>(15 - i);
    }
    return values;
}
} // namespace

// Non-const on purpose: namespace-scope const has internal linkage in C++,
// which would leave the asm references below without a definition. These
// are never written after initialization.
extern "C" {
alignas(16) std::array<std::uint64_t, 32> gXmmSentinelData = MakeXmmSentinels();
alignas(32) std::uint64_t gYmm0Sentinel[4] = {0x1111111111111111ull, 0x2222222222222222ull, 0x3333333333333333ull, 0x4444444444444444ull};
alignas(32) std::uint64_t gYmm1Sentinel[4] = {0x5555555555555555ull, 0x6666666666666666ull, 0x7777777777777777ull, 0x1881188118811881ull};
}

namespace {

int gFailures = 0;
int gChecks = 0;
int gKnownDefects = 0;

void Check(const bool condition, const std::string& what) {
    ++gChecks;
    if (condition) return;
    std::cerr << "FAIL: " << what << "\n";
    ++gFailures;
}

// A probe whose expected (intent/audit) behaviour diverges from production.
// Reported precisely, counted separately, never a suite failure: fixing
// production code is out of scope for this round (see L4_VALIDATION.md).
void KnownDefect(const bool behaviourHolds, const std::string& label, const std::string& detail) {
    ++gChecks;
    if (behaviourHolds) {
        std::cout << "probe-ok: " << label << " (expected behaviour now holds)\n";
        return;
    }
    ++gKnownDefects;
    std::cout << "KNOWN-DEFECT: " << label << ": " << detail << "\n";
}

template <typename Callable>
void CheckThrows(Callable&& callable, const std::string& what) {
    try {
        callable();
    } catch (const std::exception&) {
        Check(true, what);
        return;
    }
    Check(false, what + " did not throw");
}

std::string Hex64(const std::uint64_t value) {
    const char* digits = "0123456789abcdef";
    std::string text = "0x";
    for (int shift = 60; shift >= 0; shift -= 4) text.push_back(digits[(value >> shift) & 0xFu]);
    return text;
}

std::string HexBytes(const std::span<const std::byte> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    for (const std::byte byte : bytes) {
        const auto value = static_cast<unsigned>(byte);
        text.push_back(digits[(value >> 4u) & 0xFu]);
        text.push_back(digits[value & 0xFu]);
    }
    return text;
}

// ---------------------------------------------------------------------------
// Synthetic type table. Layout mirrors the documented RawDescriptorTypeTable
// encoding: typeIndex[type] = raw; for raw < 0x3D the entry at (raw & 63)
// holds {shift byte at +0 (masked 0x1F), derived byte at +3}, and
// derived = derivedByte << shift. Types with raw >= 0x3D carry no derived
// entry. All values are synthetic and deterministic.
// ---------------------------------------------------------------------------
struct Fixture {
    std::array<std::uint64_t, 0xB7> index{};
    std::array<std::uint8_t, 0x40 * 10> entries{};
    L4::RawDescriptorTypeTable table;

    Fixture() : table(index, entries) {
        const auto setType = [&](const std::uint32_t type, const std::uint64_t raw, const std::uint8_t shift, const std::uint8_t derivedByte) {
            index[type] = raw;
            if (raw >= 0x3Du) return; // no derived entry exists for raw >= 0x3D
            const std::size_t entry = static_cast<std::size_t>(raw & 0x3Fu) * 10u;
            entries[entry] = shift;
            entries[entry + 3] = derivedByte;
        };
        setType(1, 0, 0, 4);    // derived 4, gate 4
        setType(2, 3, 0, 16);   // derived 16, gate 4
        setType(4, 8, 1, 2);    // derived 2<<1 = 4 (exercises the shift)
        setType(5, 60, 0, 1);   // raw 0x3C boundary (largest accepted raw), derived 1
        setType(6, 61, 0, 1);   // raw 0x3D (smallest rejected raw at range check)
        setType(7, 10, 0, 3);   // derived 3, gate 3 (non-power-of-two probe)
        setType(8, 9, 0, 0);    // derived 0, gate 0 (zero-gate probe)
        setType(3, 0x40, 0, 0); // raw 64: range-raw error via the packer
    }
};

const Fixture& GetFixture() {
    static const Fixture fixture;
    return fixture;
}

// ---------------------------------------------------------------------------
// Independent reference model, re-derived from the documented guest
// semantics (l4/include/l4/*.hpp and the LAB_0135ffdb / helper-0x1764420
// notes in NativeDescriptorPacker.cpp). Where the documented semantics are
// mathematical (alignment to a gate/size), the reference uses the
// mathematical form; the matrix below only uses power-of-two gates/sizes
// for pass/fail cases, and the non-power-of-two / zero-gate divergences are
// isolated as KNOWN-DEFECT probes at the end.
// ---------------------------------------------------------------------------
struct RefInfo {
    std::uint32_t Raw;
    std::uint32_t Derived;
};

RefInfo RefLookup(const Fixture& fixture, const std::uint32_t type) {
    const auto raw = static_cast<std::uint32_t>(fixture.index[type]);
    if (raw >= 0x3Du) return {raw, 0};
    const std::size_t entry = static_cast<std::size_t>(raw & 0x3Fu) * 10u;
    const auto derived = static_cast<std::uint32_t>(fixture.entries[entry + 3]) << (fixture.entries[entry] & 0x1Fu);
    return {raw, derived};
}

// Guest helper 0x1764420 class masks (documented constants, in-tree only
// source: NativeDescriptorPacker.cpp Field2ClassMask).
std::uint64_t RefClassMask(const std::uint32_t group) {
    switch (group & 7u) {
    case 5u: return 0x079403BF800F7FE8ull;
    case 6u: return 0x0400033F800F77C0ull;
    case 7u: return 0x000238800E5700ull;
    default: return 0;
    }
}

std::uint64_t RefRangeCheck(const Fixture& fixture, const std::uint32_t type, const std::int32_t field2) {
    if (type > 0xB6u) return L4::DescriptorErrorRangeType;       // 0x8A6C001B
    const std::uint32_t raw = RefLookup(fixture, type).Raw;
    if (raw > 0x3Cu) return L4::DescriptorErrorRangeRaw;         // 0x8A6C001C
    const std::uint64_t bit = std::uint64_t{1} << (raw & 0x3Fu);
    const auto value = static_cast<std::uint32_t>(field2);
    for (const unsigned shift : {0u, 3u, 6u, 9u}) {
        const std::uint64_t mask = RefClassMask(value >> shift);
        if (mask != 0u && (bit & mask) == 0u) return L4::DescriptorErrorRangeMask; // 0x8A6C0011
    }
    return L4::DescriptorOk;
}

struct RefResult {
    std::uint64_t Code;
    std::array<std::byte, 16> Bytes{}; // meaningful only when Code == Ok
};

RefResult RefPack(const Fixture& fixture, const L4::DescriptorFields& descriptor) {
    // Guest reads a full dword at +0x0C and compares zero-extended vs 0x4D.
    if (descriptor.Type > 0x4Du) return {L4::DescriptorErrorType, {}}; // 0x8A6C0010

    const RefInfo info = RefLookup(fixture, descriptor.Type);
    std::uint32_t derived = info.Raw;
    std::uint32_t gate = 0;
    if (derived < 0x3Du) {
        derived = info.Derived;
        gate = derived < 4u ? derived : 4u;
        if (descriptor.Size < gate) return {L4::DescriptorErrorAlignment, {}}; // 0x8A6C0002
    } else {
        derived = 0;
        gate = 0;
    }

    // Stride contract (mathematical form): stride must be a multiple of the
    // gate (gate 0 = no constraint), must reach the derived size unless
    // flag bit 2 (value 4) excuses it, and the zero-stride form must carry
    // the derived size in Field1 when Field4 (as int32) is zero.
    if (gate != 0u && gate <= 4u && (descriptor.Stride % gate) != 0u) return {L4::DescriptorErrorStride, {}};
    if (descriptor.Stride != 0u && (descriptor.Flags & 4u) == 0u && descriptor.Stride < derived) return {L4::DescriptorErrorStride, {}};
    if (descriptor.Stride == 0u && static_cast<std::int32_t>(descriptor.Field4) == 0 && derived != static_cast<std::uint32_t>(descriptor.Field1)) return {L4::DescriptorErrorStride, {}};

    // Base contract: null base is an error (0x8A6C000A) unless flag bit 1
    // (value 2) is set, in which case a zero base also skips the alignment
    // check; a nonzero base is always alignment-checked against Size.
    bool checkAlignment = true;
    if ((descriptor.Flags & 2u) == 0u) {
        if (descriptor.Base == 0u) return {L4::DescriptorErrorNullBase, {}};
    } else if (descriptor.Base == 0u) {
        checkAlignment = false;
    }
    // Matrix sizes are powers of two, where (size-1)&base == base%size.
    if (checkAlignment && descriptor.Size != 0u && ((descriptor.Size - 1u) & descriptor.Base) != 0u) return {L4::DescriptorErrorAlignment, {}};

    const std::uint64_t checked = RefRangeCheck(fixture, descriptor.Type, static_cast<std::int32_t>(descriptor.Field2));
    if (static_cast<std::int32_t>(checked) != 0) return {static_cast<std::uint32_t>(checked), {}};

    RefResult result{L4::DescriptorOk, {}};
    L4::PackedDescriptor packed{};
    packed.Word0 = static_cast<std::uint32_t>(descriptor.Base);
    packed.Word1 = static_cast<std::uint32_t>(static_cast<std::uint16_t>(descriptor.Base >> 32u)) |
                   ((descriptor.Stride & 0x3FFFu) << 16u);
    packed.Word2 = static_cast<std::uint32_t>(descriptor.Field1);
    packed.Word3 = (descriptor.Type << 12u) |
                   (static_cast<std::uint32_t>(descriptor.Field2) & 0xFFFu) |
                   ((static_cast<std::uint32_t>(descriptor.Field4) & 3u) << 28u);
    if ((descriptor.Flags & 1u) != 0u) {
        packed.Word1 |= 0x80000000u;
        packed.Word3 |= 0x00E00000u;
    }
    std::memcpy(result.Bytes.data() + 0, &packed.Word0, 4);
    std::memcpy(result.Bytes.data() + 4, &packed.Word1, 4);
    std::memcpy(result.Bytes.data() + 8, &packed.Word2, 4);
    std::memcpy(result.Bytes.data() + 12, &packed.Word3, 4);
    return result;
}

// Guest descriptor layout (documented in GuestAbi.hpp): +0x00 base qword,
// +0x08 field1 qword (type is the high dword at +0x0C), +0x10 field2 dword,
// +0x14 stride dword, +0x18 size qword, +0x20 field4 qword, +0x24 flags byte.
std::array<std::byte, 0x28> Serialize(const L4::DescriptorFields& fields) {
    std::array<std::byte, 0x28> bytes{};
    const auto store = [&](const std::size_t offset, const std::uint64_t value, const std::size_t count) {
        std::memcpy(bytes.data() + offset, &value, count);
    };
    store(0x00, fields.Base, 8);
    store(0x08, fields.Field1 | (static_cast<std::uint64_t>(fields.Type) << 32u), 8);
    store(0x10, fields.Field2, 4);
    store(0x14, fields.Stride, 4);
    store(0x18, fields.Size, 8);
    store(0x20, fields.Field4, 8);
    store(0x24, fields.Flags, 1);
    return bytes;
}

L4::DescriptorFields Deserialize(const std::array<std::byte, 0x28>& bytes) {
    const auto load = [&](const std::size_t offset, const std::size_t count) {
        std::uint64_t value = 0;
        std::memcpy(&value, bytes.data() + offset, count);
        return value;
    };
    L4::DescriptorFields fields{};
    fields.Base = load(0x00, 8);
    fields.Field1 = load(0x08, 8);
    fields.Type = static_cast<std::uint32_t>(fields.Field1 >> 32u);
    fields.Field2 = load(0x10, 4);
    fields.Stride = static_cast<std::uint32_t>(load(0x14, 4));
    fields.Size = load(0x18, 8);
    fields.Field4 = load(0x20, 8);
    fields.Flags = static_cast<std::uint8_t>(load(0x24, 1));
    return fields;
}

struct ThrowingTable final : L4::DescriptorTypeTable {
    int Mode; // 1 = invalid_argument, 2 = runtime_error
    explicit ThrowingTable(const int mode) : Mode(mode) {}
    L4::DescriptorTypeInfo Lookup(std::uint16_t) const override {
        if (Mode == 1) throw std::invalid_argument("synthetic type-table failure");
        throw std::runtime_error("synthetic type-table failure");
    }
};

struct MatrixCase {
    const char* Name;
    L4::DescriptorFields Fields;
    std::uint64_t Expected;
};

L4::DescriptorFields BaseFields() {
    // Base, Field1, Field2, Stride, Size, Field4, Flags, Type
    return {0x10000ull, 4ull, 0ull, 4u, 16ull, 1ull, 0u, 1u};
}

std::vector<MatrixCase> BuildMatrix() {
    std::vector<MatrixCase> cases;
    const auto add = [&](const char* name, const L4::DescriptorFields& fields, const std::uint64_t expected) {
        cases.push_back({name, fields, expected});
    };

    { auto f = BaseFields(); add("ok-basic", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Flags = 1u; add("ok-flag1", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Type = 2u; f.Stride = 4u; f.Flags = 4u; add("ok-type2-flag4-stride-below-derived", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Type = 2u; f.Stride = 4u; add("err-stride-below-derived", f, L4::DescriptorErrorStride); }
    { auto f = BaseFields(); f.Stride = 0u; f.Field4 = 0u; f.Field1 = 4ull; add("ok-stride0-field1-eq-derived", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Stride = 0u; f.Field4 = 0u; f.Field1 = 0x100000004ull; add("ok-stride0-field1-dword-truncation", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Stride = 0u; f.Field4 = 0u; f.Field1 = 5ull; add("err-stride0-field1-mismatch", f, L4::DescriptorErrorStride); }
    { auto f = BaseFields(); f.Stride = 0u; f.Field4 = 1ull; f.Field1 = 5ull; add("ok-stride0-field4-nonzero", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Stride = 2u; add("err-stride-gate-alignment", f, L4::DescriptorErrorStride); }
    { auto f = BaseFields(); f.Type = 2u; f.Size = 2ull; add("err-align-size-below-gate", f, L4::DescriptorErrorAlignment); }
    { auto f = BaseFields(); f.Type = 0x4Eu; add("err-type-0x4e", f, L4::DescriptorErrorType); }
    { auto f = BaseFields(); f.Type = 0x10001u; add("err-type-dword-above-16bit", f, L4::DescriptorErrorType); }
    { auto f = BaseFields(); f.Base = 0u; add("err-null-base", f, L4::DescriptorErrorNullBase); }
    { auto f = BaseFields(); f.Base = 0u; f.Flags = 2u; add("ok-flag2-null-base", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Base = 0x10001ull; add("err-base-alignment", f, L4::DescriptorErrorAlignment); }
    { auto f = BaseFields(); f.Base = 0x10001ull; f.Flags = 2u; add("err-base-alignment-flag2-nonzero", f, L4::DescriptorErrorAlignment); }
    { auto f = BaseFields(); f.Field2 = 5ull; add("err-range-mask-group5", f, L4::DescriptorErrorRangeMask); }
    { auto f = BaseFields(); f.Field2 = 5ull << 9u; add("err-range-mask-group5-shift9", f, L4::DescriptorErrorRangeMask); }
    { auto f = BaseFields(); f.Field2 = 6ull << 3u; add("err-range-mask-group6", f, L4::DescriptorErrorRangeMask); }
    { auto f = BaseFields(); f.Field2 = 7ull << 6u; add("err-range-mask-group7", f, L4::DescriptorErrorRangeMask); }
    { auto f = BaseFields(); f.Type = 2u; f.Stride = 16u; f.Field2 = 5ull; add("ok-range-group5-accept", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Field2 = 1ull << 20u; add("ok-field2-high-bits-ignored", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Type = 6u; f.Stride = 0u; f.Field4 = 0u; f.Field1 = 0ull; add("err-range-raw-0x3d", f, L4::DescriptorErrorRangeRaw); }
    { auto f = BaseFields(); f.Type = 3u; f.Stride = 0u; f.Field4 = 0u; f.Field1 = 0ull; add("err-range-raw-0x40", f, L4::DescriptorErrorRangeRaw); }
    { auto f = BaseFields(); f.Type = 5u; f.Stride = 1u; add("ok-raw-boundary-0x3c", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Type = 4u; add("ok-derived-shift-decode", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Field4 = 0x100000002ull; f.Stride = 0u; f.Field1 = 999ull; add("ok-field4-dword-truncation", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Size = 4ull; add("ok-size-eq-gate", f, L4::DescriptorOk); }
    { auto f = BaseFields(); f.Size = 3ull; add("err-size-below-gate-edge", f, L4::DescriptorErrorAlignment); }
    { auto f = BaseFields(); f.Type = 2u; f.Stride = 4u; f.Flags = 5u; add("ok-flag1-flag4", f, L4::DescriptorOk); }
    return cases;
}

std::array<std::byte, 16> PackedBytes(const L4::PackedDescriptor& packed) {
    std::array<std::byte, 16> bytes{};
    std::memcpy(bytes.data() + 0, &packed.Word0, 4);
    std::memcpy(bytes.data() + 4, &packed.Word1, 4);
    std::memcpy(bytes.data() + 8, &packed.Word2, 4);
    std::memcpy(bytes.data() + 12, &packed.Word3, 4);
    return bytes;
}

void FillPackedSentinel(L4::PackedDescriptor& packed) {
    packed = {0xA5A5A5A5u, 0x5A5A5A5Au, 0xDEADBEEFu, 0xCAFEBABEu};
}

bool IsPackedSentinel(const L4::PackedDescriptor& packed) {
    return packed.Word0 == 0xA5A5A5A5u && packed.Word1 == 0x5A5A5A5Au &&
           packed.Word2 == 0xDEADBEEFu && packed.Word3 == 0xCAFEBABEu;
}

std::array<std::byte, 16> OutputSentinel() {
    std::array<std::byte, 16> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<std::byte>(0x30u + i);
    return bytes;
}

void InstallRawDeps() {
    L4::GuestAbiDependencies deps;
    deps.Types = &GetFixture().table;
    deps.RangeCheck = L4::NativeDescriptorRangeCheck;
    deps.Memory = L4::DefaultGuestMemoryOps();
    L4::InstallGuestAbiDependencies(deps);
}

// (a) Direct packer vs independent reference model.
void PhaseDirectPacker(const std::vector<MatrixCase>& cases) {
    const auto& fixture = GetFixture();
    int done = 0;
    for (const auto& testCase : cases) {
        const RefResult reference = RefPack(fixture, testCase.Fields);
        Check(reference.Code == testCase.Expected,
              std::string("ref-model self-check (") + testCase.Name + "): ref=" + Hex64(reference.Code) + " expected=" + Hex64(testCase.Expected));

        L4::PackedDescriptor packed{};
        FillPackedSentinel(packed);
        const std::uint64_t code = L4::NativeDescriptorPacker(testCase.Fields, packed, fixture.table, L4::NativeDescriptorRangeCheck);
        Check(code == testCase.Expected,
              std::string("direct packer code (") + testCase.Name + "): got=" + Hex64(code) + " expected=" + Hex64(testCase.Expected));
        if (testCase.Expected == L4::DescriptorOk) {
            Check(PackedBytes(packed) == reference.Bytes,
                  std::string("direct packer bytes (") + testCase.Name + "): got=" + HexBytes(PackedBytes(packed)) + " ref=" + HexBytes(reference.Bytes));
        } else {
            Check(IsPackedSentinel(packed), std::string("direct packer output untouched on error (") + testCase.Name + ")");
        }
        ++done;
    }
    std::cout << "[l4-validate] phase=direct-packer cases=" << done << " failures=" << gFailures << "\n";
}

// (a) Range-check error codes exercised directly (0x8A6C001B is unreachable
// through the packer, whose 0x4D gate fires first, by design).
void PhaseRangeCheckDirect() {
    const auto& fixture = GetFixture();
    struct RangeCase { const char* Name; std::uint32_t Type; std::int32_t Field2; std::uint64_t Expected; };
    const std::vector<RangeCase> rangeCases{
        {"range-type-0xb7", 0xB7u, 0, L4::DescriptorErrorRangeType},
        {"range-type-huge", 0x1000000u, 0, L4::DescriptorErrorRangeType},
        {"range-raw-0x3d", 6u, 0, L4::DescriptorErrorRangeRaw},
        {"range-raw-0x40", 3u, 0, L4::DescriptorErrorRangeRaw},
        {"range-mask-bit0-g5", 1u, 5, L4::DescriptorErrorRangeMask},
        {"range-mask-bit0-g6", 1u, 6 << 3, L4::DescriptorErrorRangeMask},
        {"range-mask-bit0-g7", 1u, 7 << 6, L4::DescriptorErrorRangeMask},
        {"range-ok-bit3-g5", 2u, 5, L4::DescriptorOk},
        {"range-ok-raw-boundary", 5u, 0, L4::DescriptorOk},
        {"range-ok-no-class", 1u, 0, L4::DescriptorOk},
    };
    for (const auto& rangeCase : rangeCases) {
        Check(RefRangeCheck(fixture, rangeCase.Type, rangeCase.Field2) == rangeCase.Expected,
              std::string("ref range self-check (") + rangeCase.Name + ")");
        const std::uint64_t code = L4::NativeDescriptorRangeCheck(fixture.table, rangeCase.Type, rangeCase.Field2);
        Check(code == rangeCase.Expected,
              std::string("direct range code (") + rangeCase.Name + "): got=" + Hex64(code) + " expected=" + Hex64(rangeCase.Expected));
    }
    std::cout << "[l4-validate] phase=range-direct cases=" << rangeCases.size() << " failures=" << gFailures << "\n";
}

// (a)+(d) GuestAbi entry without a trampoline: native result must equal the
// reference, and the 16-byte output must be written only on success.
void PhaseGuestAbiNoTrampoline(const std::vector<MatrixCase>& cases) {
    const auto& fixture = GetFixture();
    InstallRawDeps();
    L4::SetFallbackTrampoline(0);
    int done = 0;
    for (const auto& testCase : cases) {
        const RefResult reference = RefPack(fixture, testCase.Fields);
        std::array<std::byte, 0x28> descriptor = Serialize(testCase.Fields);
        std::array<std::byte, 16> output = OutputSentinel();
        const std::uint64_t code = L4::KytyL4DescriptorPacker(
            reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(code == testCase.Expected,
              std::string("guestabi code (") + testCase.Name + "): got=" + Hex64(code) + " expected=" + Hex64(testCase.Expected));
        if (testCase.Expected == L4::DescriptorOk) {
            Check(output == reference.Bytes,
                  std::string("guestabi bytes (") + testCase.Name + "): got=" + HexBytes(output) + " ref=" + HexBytes(reference.Bytes));
        } else {
            Check(output == OutputSentinel(),
                  std::string("guestabi output untouched on error (") + testCase.Name + "): got=" + HexBytes(output));
        }
        ++done;
    }

    // Fail-closed sentinel with no type table installed.
    L4::InstallGuestAbiDependencies({});
    {
        auto fields = BaseFields();
        std::array<std::byte, 0x28> descriptor = Serialize(fields);
        std::array<std::byte, 16> output = OutputSentinel();
        const std::uint64_t code = L4::KytyL4DescriptorPacker(
            reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(code == L4::DescriptorErrorUnavailable, "guestabi unavailable sentinel code: got=" + Hex64(code));
        Check(output == OutputSentinel(), "guestabi unavailable leaves output untouched");
    }

    // Throwing type tables: the direct packer propagates; the GuestAbi
    // entry converts invalid_argument to the type error and anything else
    // to the unavailable sentinel, output untouched in both cases.
    const ThrowingTable invalidTable(1);
    const ThrowingTable runtimeTable(2);
    {
        auto fields = BaseFields();
        L4::PackedDescriptor packed{};
        FillPackedSentinel(packed);
        CheckThrows([&] { (void)L4::NativeDescriptorPacker(fields, packed, invalidTable, L4::NativeDescriptorRangeCheck); },
                    "direct packer propagates table invalid_argument");
        Check(IsPackedSentinel(packed), "direct packer output untouched when lookup throws");
    }
    for (const auto& tableCase : {std::pair<const ThrowingTable*, const char*>{&invalidTable, "invalid_argument"},
                                  std::pair<const ThrowingTable*, const char*>{&runtimeTable, "runtime_error"}}) {
        L4::GuestAbiDependencies deps;
        deps.Types = tableCase.first;
        deps.RangeCheck = L4::NativeDescriptorRangeCheck;
        deps.Memory = L4::DefaultGuestMemoryOps();
        L4::InstallGuestAbiDependencies(deps);
        auto fields = BaseFields();
        std::array<std::byte, 0x28> descriptor = Serialize(fields);
        std::array<std::byte, 16> output = OutputSentinel();
        const std::uint64_t code = L4::KytyL4DescriptorPacker(
            reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        const std::uint64_t expected = tableCase.first == &invalidTable ? L4::DescriptorErrorType : L4::DescriptorErrorUnavailable;
        Check(code == expected, std::string("guestabi throwing table (") + tableCase.second + "): got=" + Hex64(code));
        Check(output == OutputSentinel(), std::string("guestabi throwing table output untouched (") + tableCase.second + ")");
        ++done;
    }

    InstallRawDeps();
    std::cout << "[l4-validate] phase=guestabi-no-trampoline cases=" << done + 1 << " failures=" << gFailures << "\n";
}

// (d) Dedicated out-buffer-untouched sweep over every error case, at both
// levels, with fresh sentinels per call.
void PhaseOutUntouched(const std::vector<MatrixCase>& cases) {
    const auto& fixture = GetFixture();
    InstallRawDeps();
    L4::SetFallbackTrampoline(0);
    int done = 0;
    for (const auto& testCase : cases) {
        if (testCase.Expected == L4::DescriptorOk) continue;
        L4::PackedDescriptor packed{};
        FillPackedSentinel(packed);
        (void)L4::NativeDescriptorPacker(testCase.Fields, packed, fixture.table, L4::NativeDescriptorRangeCheck);
        Check(IsPackedSentinel(packed), std::string("out-untouched packer (") + testCase.Name + ")");

        std::array<std::byte, 0x28> descriptor = Serialize(testCase.Fields);
        std::array<std::byte, 16> output = OutputSentinel();
        (void)L4::KytyL4DescriptorPacker(reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(output == OutputSentinel(), std::string("out-untouched guestabi (") + testCase.Name + "): got=" + HexBytes(output));
        ++done;
    }
    std::cout << "[l4-validate] phase=out-untouched error-cases=" << done << " failures=" << gFailures << "\n";
}

} // namespace

// Synthetic guest for the fallback-equivalence phase: implements the
// documented guest contract (write output only on success, return the
// error code untouched-output otherwise) via the reference model, and
// counts invocations so the phase can prove the trampoline ran (errors)
// or did not run (successes).
extern "C" std::uint64_t SyntheticGuestImpl(const std::uint64_t output, const std::uint64_t descriptor) {
    ++gSynGuestCalls;
    std::array<std::byte, 0x28> bytes{};
    std::memcpy(bytes.data(), reinterpret_cast<const void*>(descriptor), bytes.size());
    const RefResult reference = RefPack(GetFixture(), Deserialize(bytes));
    if (reference.Code == L4::DescriptorOk) {
        std::memcpy(reinterpret_cast<void*>(output), reference.Bytes.data(), reference.Bytes.size());
    }
    return reference.Code;
}

#if defined(__x86_64__) && !defined(_WIN32)

// Naked caller (ACCEL-L4-VALIDATE): keeps (out, desc) in RDI/RSI from its
// own caller, loads sentinels into every SysV volatile register
// (RAX, RCX, RDX, R8-R11, XMM0-15) and into callee-saved RBX/RBP/R12-R15,
// calls KytyL4DescriptorPacker, records all of them plus RSP after the
// call, and returns the entry's RAX. RSP is balanced by an extra sub/add 8
// so the call presents standard SysV alignment despite the six pushes.
extern "C" __attribute__((naked)) std::uint64_t CallPackerAllSentinels(std::uint64_t, std::uint64_t) {
    __asm__ volatile(
        "movq %rsp, gValSentRspEntry(%rip)\n\t"
        "pushq %rbp\n\t"
        "pushq %rbx\n\t"
        "pushq %r12\n\t"
        "pushq %r13\n\t"
        "pushq %r14\n\t"
        "pushq %r15\n\t"
        "subq $8, %rsp\n\t"
        "movabs $0xB10000000000000B, %rbx\n\t"
        "movabs $0xB10000000000000D, %rbp\n\t"
        "movabs $0xC100000000000012, %r12\n\t"
        "movabs $0xC100000000000013, %r13\n\t"
        "movabs $0xC100000000000014, %r14\n\t"
        "movabs $0xC100000000000015, %r15\n\t"
        "movdqu gXmmSentinelData+0(%rip), %xmm0\n\t"
        "movdqu gXmmSentinelData+16(%rip), %xmm1\n\t"
        "movdqu gXmmSentinelData+32(%rip), %xmm2\n\t"
        "movdqu gXmmSentinelData+48(%rip), %xmm3\n\t"
        "movdqu gXmmSentinelData+64(%rip), %xmm4\n\t"
        "movdqu gXmmSentinelData+80(%rip), %xmm5\n\t"
        "movdqu gXmmSentinelData+96(%rip), %xmm6\n\t"
        "movdqu gXmmSentinelData+112(%rip), %xmm7\n\t"
        "movdqu gXmmSentinelData+128(%rip), %xmm8\n\t"
        "movdqu gXmmSentinelData+144(%rip), %xmm9\n\t"
        "movdqu gXmmSentinelData+160(%rip), %xmm10\n\t"
        "movdqu gXmmSentinelData+176(%rip), %xmm11\n\t"
        "movdqu gXmmSentinelData+192(%rip), %xmm12\n\t"
        "movdqu gXmmSentinelData+208(%rip), %xmm13\n\t"
        "movdqu gXmmSentinelData+224(%rip), %xmm14\n\t"
        "movdqu gXmmSentinelData+240(%rip), %xmm15\n\t"
        "movabs $0x5A00000000000002, %rcx\n\t"
        "movabs $0x5A00000000000003, %rdx\n\t"
        "movabs $0x5A00000000000008, %r8\n\t"
        "movabs $0x5A00000000000009, %r9\n\t"
        "movabs $0x5A0000000000000A, %r10\n\t"
        "movabs $0x5A0000000000000B, %r11\n\t"
        "movabs $0x5A00000000000001, %rax\n\t"
        "call KytyL4DescriptorPacker\n\t"
        "movq %rax, gAfterRax(%rip)\n\t"
        "movq %rcx, gAfterRcx(%rip)\n\t"
        "movq %rdx, gAfterRdx(%rip)\n\t"
        "movq %rsi, gAfterRsi(%rip)\n\t"
        "movq %rdi, gAfterRdi(%rip)\n\t"
        "movq %r8, gAfterR8(%rip)\n\t"
        "movq %r9, gAfterR9(%rip)\n\t"
        "movq %r10, gAfterR10(%rip)\n\t"
        "movq %r11, gAfterR11(%rip)\n\t"
        "movq %rbx, gAfterRbx(%rip)\n\t"
        "movq %rbp, gAfterRbp(%rip)\n\t"
        "movq %r12, gAfterR12(%rip)\n\t"
        "movq %r13, gAfterR13(%rip)\n\t"
        "movq %r14, gAfterR14(%rip)\n\t"
        "movq %r15, gAfterR15(%rip)\n\t"
        "movdqu %xmm0, gAfterXmmData+0(%rip)\n\t"
        "movdqu %xmm1, gAfterXmmData+16(%rip)\n\t"
        "movdqu %xmm2, gAfterXmmData+32(%rip)\n\t"
        "movdqu %xmm3, gAfterXmmData+48(%rip)\n\t"
        "movdqu %xmm4, gAfterXmmData+64(%rip)\n\t"
        "movdqu %xmm5, gAfterXmmData+80(%rip)\n\t"
        "movdqu %xmm6, gAfterXmmData+96(%rip)\n\t"
        "movdqu %xmm7, gAfterXmmData+112(%rip)\n\t"
        "movdqu %xmm8, gAfterXmmData+128(%rip)\n\t"
        "movdqu %xmm9, gAfterXmmData+144(%rip)\n\t"
        "movdqu %xmm10, gAfterXmmData+160(%rip)\n\t"
        "movdqu %xmm11, gAfterXmmData+176(%rip)\n\t"
        "movdqu %xmm12, gAfterXmmData+192(%rip)\n\t"
        "movdqu %xmm13, gAfterXmmData+208(%rip)\n\t"
        "movdqu %xmm14, gAfterXmmData+224(%rip)\n\t"
        "movdqu %xmm15, gAfterXmmData+240(%rip)\n\t"
        "addq $8, %rsp\n\t"
        "popq %r15\n\t"
        "popq %r14\n\t"
        "popq %r13\n\t"
        "popq %r12\n\t"
        "popq %rbx\n\t"
        "popq %rbp\n\t"
        "movq %rsp, gValSentRspExit(%rip)\n\t"
        "ret\n\t");
}

// Synthetic-guest trampoline backed by SyntheticGuestImpl: records the
// full register state at replay entry (the state the GuestAbi fallback
// restore must reproduce), then tail-jumps to the C++ guest so RDI/RSI
// and the stack arrive exactly as at a normal call. Only RIP-relative
// stores are used before the jump, so no register is clobbered by the
// recording itself (RAX is stored before anything can overwrite it).
extern "C" __attribute__((naked)) std::uint64_t SyntheticGuestTrampoline() {
    __asm__ volatile(
        "movq %rax, gTrampRax(%rip)\n\t"
        "movq %rcx, gTrampRcx(%rip)\n\t"
        "movq %rdx, gTrampRdx(%rip)\n\t"
        "movq %rsi, gTrampRsi(%rip)\n\t"
        "movq %rdi, gTrampRdi(%rip)\n\t"
        "movq %r8, gTrampR8(%rip)\n\t"
        "movq %r9, gTrampR9(%rip)\n\t"
        "movq %r10, gTrampR10(%rip)\n\t"
        "movq %r11, gTrampR11(%rip)\n\t"
        "movq %rbx, gTrampRbx(%rip)\n\t"
        "movq %rbp, gTrampRbp(%rip)\n\t"
        "movq %r12, gTrampR12(%rip)\n\t"
        "movq %r13, gTrampR13(%rip)\n\t"
        "movq %r14, gTrampR14(%rip)\n\t"
        "movq %r15, gTrampR15(%rip)\n\t"
        "movq %rsp, gTrampRsp(%rip)\n\t"
        "movdqu %xmm0, gTrampXmmData+0(%rip)\n\t"
        "movdqu %xmm1, gTrampXmmData+16(%rip)\n\t"
        "movdqu %xmm2, gTrampXmmData+32(%rip)\n\t"
        "movdqu %xmm3, gTrampXmmData+48(%rip)\n\t"
        "movdqu %xmm4, gTrampXmmData+64(%rip)\n\t"
        "movdqu %xmm5, gTrampXmmData+80(%rip)\n\t"
        "movdqu %xmm6, gTrampXmmData+96(%rip)\n\t"
        "movdqu %xmm7, gTrampXmmData+112(%rip)\n\t"
        "movdqu %xmm8, gTrampXmmData+128(%rip)\n\t"
        "movdqu %xmm9, gTrampXmmData+144(%rip)\n\t"
        "movdqu %xmm10, gTrampXmmData+160(%rip)\n\t"
        "movdqu %xmm11, gTrampXmmData+176(%rip)\n\t"
        "movdqu %xmm12, gTrampXmmData+192(%rip)\n\t"
        "movdqu %xmm13, gTrampXmmData+208(%rip)\n\t"
        "movdqu %xmm14, gTrampXmmData+224(%rip)\n\t"
        "movdqu %xmm15, gTrampXmmData+240(%rip)\n\t"
        "jmp SyntheticGuestImpl\n\t");
}

// Register-preserving minimal guest: records the replay-entry state, then
// returns a fixed code without touching any other register. Models the
// documented real-guest early-error behaviour (preserve volatile state,
// LAB_0135ffdb) for the preservation-through-fallback check.
extern "C" __attribute__((naked)) std::uint64_t MinimalGuest() {
    __asm__ volatile(
        "movq %rax, gTrampRax(%rip)\n\t"
        "movq %rcx, gTrampRcx(%rip)\n\t"
        "movq %rdx, gTrampRdx(%rip)\n\t"
        "movq %rsi, gTrampRsi(%rip)\n\t"
        "movq %rdi, gTrampRdi(%rip)\n\t"
        "movq %r8, gTrampR8(%rip)\n\t"
        "movq %r9, gTrampR9(%rip)\n\t"
        "movq %r10, gTrampR10(%rip)\n\t"
        "movq %r11, gTrampR11(%rip)\n\t"
        "movq %rbx, gTrampRbx(%rip)\n\t"
        "movq %rbp, gTrampRbp(%rip)\n\t"
        "movq %r12, gTrampR12(%rip)\n\t"
        "movq %r13, gTrampR13(%rip)\n\t"
        "movq %r14, gTrampR14(%rip)\n\t"
        "movq %r15, gTrampR15(%rip)\n\t"
        "movq %rsp, gTrampRsp(%rip)\n\t"
        "movdqu %xmm0, gTrampXmmData+0(%rip)\n\t"
        "movdqu %xmm1, gTrampXmmData+16(%rip)\n\t"
        "movdqu %xmm2, gTrampXmmData+32(%rip)\n\t"
        "movdqu %xmm3, gTrampXmmData+48(%rip)\n\t"
        "movdqu %xmm4, gTrampXmmData+64(%rip)\n\t"
        "movdqu %xmm5, gTrampXmmData+80(%rip)\n\t"
        "movdqu %xmm6, gTrampXmmData+96(%rip)\n\t"
        "movdqu %xmm7, gTrampXmmData+112(%rip)\n\t"
        "movdqu %xmm8, gTrampXmmData+128(%rip)\n\t"
        "movdqu %xmm9, gTrampXmmData+144(%rip)\n\t"
        "movdqu %xmm10, gTrampXmmData+160(%rip)\n\t"
        "movdqu %xmm11, gTrampXmmData+176(%rip)\n\t"
        "movdqu %xmm12, gTrampXmmData+192(%rip)\n\t"
        "movdqu %xmm13, gTrampXmmData+208(%rip)\n\t"
        "movdqu %xmm14, gTrampXmmData+224(%rip)\n\t"
        "movdqu %xmm15, gTrampXmmData+240(%rip)\n\t"
        "movl $0x1234, %eax\n\t"
        "ret\n\t");
}

// YMM probe caller: loads distinct 256-bit sentinels into YMM0/YMM1, calls
// the entry, records the full registers. Only called when AVX is present.
extern "C" __attribute__((naked)) std::uint64_t CallPackerWithYmm(std::uint64_t, std::uint64_t) {
    // sub/add 8: present standard SysV call alignment to the entry (at
    // naked-function entry RSP%16==8 already, so an unadjusted call would
    // enter KytyL4DescriptorPacker misaligned by 8).
    __asm__ volatile(
        "subq $8, %rsp\n\t"
        "vmovdqu gYmm0Sentinel(%rip), %ymm0\n\t"
        "vmovdqu gYmm1Sentinel(%rip), %ymm1\n\t"
        "call KytyL4DescriptorPacker\n\t"
        "vmovdqu %ymm0, gAfterYmm0(%rip)\n\t"
        "vmovdqu %ymm1, gAfterYmm1(%rip)\n\t"
        "vzeroupper\n\t"
        "addq $8, %rsp\n\t"
        "ret\n\t");
}

// YMM-recording minimal guest for the fallback half of the YMM probe.
extern "C" __attribute__((naked)) std::uint64_t MinimalGuestYmm() {
    __asm__ volatile(
        "vmovdqu %ymm0, gTrampYmm0(%rip)\n\t"
        "vmovdqu %ymm1, gTrampYmm1(%rip)\n\t"
        "vzeroupper\n\t"
        "movl $0x1234, %eax\n\t"
        "ret\n\t");
}

// MXCSR/x87 probe caller: installs non-default control state, calls the
// entry, records the state, then restores the caller's original state so
// the C++ test driver never runs under the probe state.
extern "C" __attribute__((naked)) std::uint64_t CallPackerWithFpState(std::uint64_t, std::uint64_t) {
    __asm__ volatile(
        "subq $8, %rsp\n\t"
        "stmxcsr gMxcsrBefore(%rip)\n\t"
        "fnstcw gX87CwBefore(%rip)\n\t"
        "ldmxcsr gMxcsrCustom(%rip)\n\t"
        "fldcw gX87CwCustom(%rip)\n\t"
        "call KytyL4DescriptorPacker\n\t"
        "stmxcsr gMxcsrAfter(%rip)\n\t"
        "fnstcw gX87CwAfter(%rip)\n\t"
        "ldmxcsr gMxcsrBefore(%rip)\n\t"
        "fldcw gX87CwBefore(%rip)\n\t"
        "addq $8, %rsp\n\t"
        "ret\n\t");
}

#endif // defined(__x86_64__) && !defined(_WIN32)

extern "C" std::uint64_t SyntheticGuestImpl(std::uint64_t, std::uint64_t);
#if defined(__x86_64__) && !defined(_WIN32)
extern "C" std::uint64_t CallPackerAllSentinels(std::uint64_t, std::uint64_t);
extern "C" std::uint64_t SyntheticGuestTrampoline();
extern "C" std::uint64_t MinimalGuest();
extern "C" std::uint64_t CallPackerWithYmm(std::uint64_t, std::uint64_t);
extern "C" std::uint64_t MinimalGuestYmm();
extern "C" std::uint64_t CallPackerWithFpState(std::uint64_t, std::uint64_t);
#endif

namespace {

std::uint64_t AddressOfGuestAbiEntryTrampoline(const bool minimal) {
#if defined(__x86_64__) && !defined(_WIN32)
    return reinterpret_cast<std::uint64_t>(minimal ? &MinimalGuest : &SyntheticGuestTrampoline);
#else
    (void)minimal;
    return 0;
#endif
}

void ResetNakedRecords() {
    gAfterRax = gAfterRcx = gAfterRdx = gAfterRsi = gAfterRdi = 0;
    gAfterR8 = gAfterR9 = gAfterR10 = gAfterR11 = 0;
    gAfterRbx = gAfterRbp = gAfterR12 = gAfterR13 = gAfterR14 = gAfterR15 = 0;
    gTrampRax = gTrampRcx = gTrampRdx = gTrampRsi = gTrampRdi = 0;
    gTrampR8 = gTrampR9 = gTrampR10 = gTrampR11 = 0;
    gTrampRbx = gTrampRbp = gTrampR12 = gTrampR13 = gTrampR14 = gTrampR15 = 0;
    gTrampRsp = 0;
    std::memset(gAfterXmmData, 0, sizeof(gAfterXmmData));
    std::memset(gTrampXmmData, 0, sizeof(gTrampXmmData));
}

bool XmmMatchesSentinel(const std::uint8_t* data) {
    return std::memcmp(data, gXmmSentinelData.data(), sizeof(gXmmSentinelData)) == 0;
}

void CheckAfterSentinelsNative(const char* label, const std::uint64_t out, const std::uint64_t desc) {
    // Native paths (success or error without fallback) restore every
    // volatile except RAX, which carries the result.
    Check(gAfterRcx == kSentRcx, std::string(label) + ": rcx preserved");
    Check(gAfterRdx == kSentRdx, std::string(label) + ": rdx preserved");
    Check(gAfterRsi == desc, std::string(label) + ": rsi preserved");
    Check(gAfterRdi == out, std::string(label) + ": rdi preserved");
    Check(gAfterR8 == kSentR8, std::string(label) + ": r8 preserved");
    Check(gAfterR9 == kSentR9, std::string(label) + ": r9 preserved");
    Check(gAfterR10 == kSentR10, std::string(label) + ": r10 preserved");
    Check(gAfterR11 == kSentR11, std::string(label) + ": r11 preserved");
    Check(gAfterRbx == kSentRbx, std::string(label) + ": rbx (callee-saved) preserved");
    Check(gAfterRbp == kSentRbp, std::string(label) + ": rbp (callee-saved) preserved");
    Check(gAfterR12 == kSentR12, std::string(label) + ": r12 (callee-saved) preserved");
    Check(gAfterR13 == kSentR13, std::string(label) + ": r13 (callee-saved) preserved");
    Check(gAfterR14 == kSentR14, std::string(label) + ": r14 (callee-saved) preserved");
    Check(gAfterR15 == kSentR15, std::string(label) + ": r15 (callee-saved) preserved");
    Check(XmmMatchesSentinel(gAfterXmmData), std::string(label) + ": xmm0-15 (full 128-bit) preserved");
    Check(gValSentRspEntry != 0 && gValSentRspExit == gValSentRspEntry, std::string(label) + ": rsp balanced");
}

void CheckTrampolineEntrySentinels(const char* label, const std::uint64_t out, const std::uint64_t desc) {
    // State the replayed guest code must observe: exactly the entry state.
    Check(gTrampRax == kSentRax, std::string(label) + ": trampoline sees entry rax");
    Check(gTrampRcx == kSentRcx, std::string(label) + ": trampoline sees entry rcx");
    Check(gTrampRdx == kSentRdx, std::string(label) + ": trampoline sees entry rdx");
    Check(gTrampRsi == desc, std::string(label) + ": trampoline sees entry rsi=descriptor");
    Check(gTrampRdi == out, std::string(label) + ": trampoline sees entry rdi=output");
    Check(gTrampR8 == kSentR8, std::string(label) + ": trampoline sees entry r8");
    Check(gTrampR9 == kSentR9, std::string(label) + ": trampoline sees entry r9");
    Check(gTrampR10 == kSentR10, std::string(label) + ": trampoline sees entry r10");
    Check(gTrampR11 == kSentR11, std::string(label) + ": trampoline sees entry r11");
    Check(gTrampRbx == kSentRbx, std::string(label) + ": trampoline sees entry rbx");
    Check(gTrampRbp == kSentRbp, std::string(label) + ": trampoline sees entry rbp");
    Check(gTrampR12 == kSentR12, std::string(label) + ": trampoline sees entry r12");
    Check(gTrampR13 == kSentR13, std::string(label) + ": trampoline sees entry r13");
    Check(gTrampR14 == kSentR14, std::string(label) + ": trampoline sees entry r14");
    Check(gTrampR15 == kSentR15, std::string(label) + ": trampoline sees entry r15");
    Check(XmmMatchesSentinel(gTrampXmmData), std::string(label) + ": trampoline sees entry xmm0-15 (full 128-bit)");
}

// (c) Error->fallback equivalence over the whole matrix.
void PhaseFallbackEquivalence(const std::vector<MatrixCase>& cases) {
#if !defined(__x86_64__) || defined(_WIN32)
    // The fallback jump exists only in the naked x86-64 SysV entry; the
    // plain wrapper used elsewhere returns the native code directly.
    (void)cases;
    std::cout << "[l4-validate] phase=fallback-equivalence SKIPPED (not x86_64 SysV)\n";
    return;
#else
    InstallRawDeps();
    L4::SetFallbackTrampoline(reinterpret_cast<std::uint64_t>(&SyntheticGuestTrampoline));
    int done = 0;
    for (const auto& testCase : cases) {
        std::array<std::byte, 0x28> descriptor = Serialize(testCase.Fields);

        std::array<std::byte, 16> directOutput = OutputSentinel();
        const std::uint64_t directCode = SyntheticGuestImpl(
            reinterpret_cast<std::uint64_t>(directOutput.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));

        const std::uint64_t callsBefore = gSynGuestCalls;
        std::array<std::byte, 16> throughOutput = OutputSentinel();
        const std::uint64_t throughCode = L4::KytyL4DescriptorPacker(
            reinterpret_cast<std::uint64_t>(throughOutput.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        const std::uint64_t callsDuring = gSynGuestCalls - callsBefore;

        Check(throughCode == directCode,
              std::string("fallback equivalence code (") + testCase.Name + "): through=" + Hex64(throughCode) + " direct=" + Hex64(directCode));
        Check(throughOutput == directOutput,
              std::string("fallback equivalence output (") + testCase.Name + "): through=" + HexBytes(throughOutput) + " direct=" + HexBytes(directOutput));
        if (testCase.Expected == L4::DescriptorOk) {
            Check(callsDuring == 0, std::string("fallback not taken on success (") + testCase.Name + ")");
        } else {
            Check(callsDuring == 1, std::string("fallback taken exactly once on error (") + testCase.Name + "): calls=" + std::to_string(callsDuring));
        }
        ++done;
    }

    // Throwing table: the native path converts the failure to the type
    // error without a trampoline; through the entry the fallback runs the
    // guest, so the caller-visible result is the guest's. This documents
    // that fallback masks native code divergence by design (the guest
    // decides), which is why the A/B protocol in L4_VALIDATION.md also
    // records the native-alone result.
    {
        const ThrowingTable invalidTable(1);
        L4::GuestAbiDependencies deps;
        deps.Types = &invalidTable;
        deps.RangeCheck = L4::NativeDescriptorRangeCheck;
        deps.Memory = L4::DefaultGuestMemoryOps();
        L4::InstallGuestAbiDependencies(deps);
        auto fields = BaseFields();
        std::array<std::byte, 0x28> descriptor = Serialize(fields);
        std::array<std::byte, 16> directOutput = OutputSentinel();
        const std::uint64_t directCode = SyntheticGuestImpl(
            reinterpret_cast<std::uint64_t>(directOutput.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        std::array<std::byte, 16> throughOutput = OutputSentinel();
        const std::uint64_t throughCode = L4::KytyL4DescriptorPacker(
            reinterpret_cast<std::uint64_t>(throughOutput.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(throughCode == directCode && throughOutput == directOutput,
              "fallback equivalence with throwing table (guest decides)");
        ++done;
    }

    InstallRawDeps();
    L4::SetFallbackTrampoline(0);
    std::cout << "[l4-validate] phase=fallback-equivalence cases=" << done << " failures=" << gFailures << "\n";
#endif
}

// (b) Volatile-register preservation across entry + fallback paths.
void PhaseVolatilePreservation() {
#if !defined(__x86_64__) || defined(_WIN32)
    std::cout << "[l4-validate] phase=volatile-preservation SKIPPED (not x86_64 SysV)\n";
    return;
#else
    InstallRawDeps();

    // Native success path.
    {
        L4::SetFallbackTrampoline(0);
        auto fields = BaseFields();
        std::array<std::byte, 0x28> descriptor = Serialize(fields);
        std::array<std::byte, 16> output = OutputSentinel();
        ResetNakedRecords();
        const std::uint64_t code = CallPackerAllSentinels(
            reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(code == L4::DescriptorOk && gAfterRax == L4::DescriptorOk, "volatile/native-success: rax=0");
        CheckAfterSentinelsNative("volatile/native-success", reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
    }

    // Native error without a trampoline: error code returned directly,
    // every other volatile restored, output untouched.
    {
        L4::SetFallbackTrampoline(0);
        auto fields = BaseFields();
        fields.Type = 0x4Eu;
        std::array<std::byte, 0x28> descriptor = Serialize(fields);
        std::array<std::byte, 16> output = OutputSentinel();
        ResetNakedRecords();
        const std::uint64_t code = CallPackerAllSentinels(
            reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(code == L4::DescriptorErrorType && gAfterRax == L4::DescriptorErrorType, "volatile/native-error: rax=type error");
        CheckAfterSentinelsNative("volatile/native-error", reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(output == OutputSentinel(), "volatile/native-error: output untouched");
    }

    // Fallback to the register-preserving minimal guest: the guest must
    // observe the exact entry state, and (because that guest preserves
    // volatiles like the documented real-guest early-error path) the
    // caller must observe the sentinels again afterwards, except
    // RAX = guest result.
    {
        L4::SetFallbackTrampoline(reinterpret_cast<std::uint64_t>(&MinimalGuest));
        auto fields = BaseFields();
        fields.Type = 0x4Eu;
        std::array<std::byte, 0x28> descriptor = Serialize(fields);
        std::array<std::byte, 16> output = OutputSentinel();
        ResetNakedRecords();
        const std::uint64_t code = CallPackerAllSentinels(
            reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(code == kMinimalGuestResult && gAfterRax == kMinimalGuestResult, "volatile/fallback-minimal: rax=guest result");
        CheckTrampolineEntrySentinels("volatile/fallback-minimal", reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        CheckAfterSentinelsNative("volatile/fallback-minimal", reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(output == OutputSentinel(), "volatile/fallback-minimal: output untouched by guest error path");
    }

    // Fallback to the full synthetic guest (C++): the guest observes the
    // exact entry state; its own clobbers afterwards are its SysV right,
    // so only RAX (its result) and callee-saved state are asserted here.
    {
        L4::SetFallbackTrampoline(reinterpret_cast<std::uint64_t>(&SyntheticGuestTrampoline));
        auto fields = BaseFields();
        fields.Field2 = 5ull; // range-mask error
        std::array<std::byte, 0x28> descriptor = Serialize(fields);
        std::array<std::byte, 16> output = OutputSentinel();
        ResetNakedRecords();
        const std::uint64_t callsBefore = gSynGuestCalls;
        const std::uint64_t code = CallPackerAllSentinels(
            reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(code == L4::DescriptorErrorRangeMask, "volatile/fallback-full-guest: rax=range mask");
        Check(gSynGuestCalls - callsBefore == 1, "volatile/fallback-full-guest: guest ran once");
        CheckTrampolineEntrySentinels("volatile/fallback-full-guest", reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(gAfterRbx == kSentRbx && gAfterRbp == kSentRbp && gAfterR12 == kSentR12 &&
                  gAfterR13 == kSentR13 && gAfterR14 == kSentR14 && gAfterR15 == kSentR15,
              "volatile/fallback-full-guest: callee-saved preserved");
        Check(gValSentRspEntry != 0 && gValSentRspExit == gValSentRspEntry, "volatile/fallback-full-guest: rsp balanced");
        Check(output == OutputSentinel(), "volatile/fallback-full-guest: output untouched");
    }

    L4::SetFallbackTrampoline(0);
    std::cout << "[l4-validate] phase=volatile-preservation failures=" << gFailures << "\n";
#endif
}

// KNOWN-DEFECT probes: byte-mask idiom vs mathematical intent, and the
// audit §5.1(e) residual FP/vector state. Printed, never fatal.
void PhaseKnownDefectProbes() {
    const auto& fixture = GetFixture();

    // Probe 1: gate=3 (derived=3). Intent: stride 3 is a multiple of 3 and
    // reaches derived, so the pack must succeed. Production tests
    // (gate-1)&stride = 2&3 != 0 and returns the stride error.
    {
        auto f = BaseFields();
        f.Type = 7u;
        f.Stride = 3u;
        const RefResult reference = RefPack(fixture, f);
        L4::PackedDescriptor packed{};
        FillPackedSentinel(packed);
        const std::uint64_t code = L4::NativeDescriptorPacker(f, packed, fixture.table, L4::NativeDescriptorRangeCheck);
        KnownDefect(code == reference.Code && reference.Code == L4::DescriptorOk,
                    "gate3 stride idiom",
                    "type=7 derived=3 gate=3 stride=3 size=16 base=0x10000 field4=1: intent/ref=0x0 (ok), actual=" + Hex64(code) +
                        " (stride error 0x8A6C002E from (gate-1)&stride); no in-repo guest bytes decide which form the guest uses");
    }

    // Probe 2: gate=0 (derived=0, raw<0x3D). Intent: no gate constraint, so
    // stride 16 with field4!=0 packs successfully. Production computes
    // (0-1)&stride != 0 (unsigned underflow) and returns the stride error.
    {
        auto f = BaseFields();
        f.Type = 8u;
        f.Stride = 16u;
        const RefResult reference = RefPack(fixture, f);
        L4::PackedDescriptor packed{};
        FillPackedSentinel(packed);
        const std::uint64_t code = L4::NativeDescriptorPacker(f, packed, fixture.table, L4::NativeDescriptorRangeCheck);
        KnownDefect(code == reference.Code && reference.Code == L4::DescriptorOk,
                    "gate0 stride idiom",
                    "type=8 raw=9 derived=0 gate=0 stride=16 size=16 base=0x10000 field4=1: intent/ref=0x0 (ok), actual=" + Hex64(code) +
                        " (stride error 0x8A6C002E from (gate-1) underflow); guest-asm intent not decidable in-repo");
    }

    // Probe 3: non-power-of-two Size. Intent: base 0x8000 is not a multiple
    // of 24, so the alignment check must fail. Production tests
    // (size-1)&base = 23&0x8000 == 0 and packs successfully.
    {
        auto f = BaseFields();
        f.Size = 24ull;
        f.Base = 0x8000ull;
        L4::PackedDescriptor packed{};
        FillPackedSentinel(packed);
        const std::uint64_t code = L4::NativeDescriptorPacker(f, packed, fixture.table, L4::NativeDescriptorRangeCheck);
        const bool intentHolds = code == L4::DescriptorErrorAlignment;
        KnownDefect(intentHolds,
                    "size24 alignment idiom",
                    "type=1 size=24 base=0x8000 stride=4: intent=0x8A6C0002 (0x8000%24=8), actual=" + Hex64(code) +
                        " ((size-1)&base==0 passes); real sizes are power-of-two by construction, guest idiom undecidable in-repo");
    }

#if defined(__x86_64__) && !defined(_WIN32)
    __builtin_cpu_init();
    const bool hasAvx = __builtin_cpu_supports("avx") != 0;
    if (hasAvx) {
        InstallRawDeps();
        // Probe 4 (audit §5.1e confirmed residual): YMM upper halves are
        // not saved/restored by the entry (legacy movdqu restore zeroes
        // them). Native-success path: caller-visible after the call.
        {
            L4::SetFallbackTrampoline(0);
            auto fields = BaseFields();
            std::array<std::byte, 0x28> descriptor = Serialize(fields);
            std::array<std::byte, 16> output{};
            std::memset(gAfterYmm0, 0, sizeof(gAfterYmm0));
            std::memset(gAfterYmm1, 0, sizeof(gAfterYmm1));
            (void)CallPackerWithYmm(reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
            const bool upper0 = std::memcmp(gAfterYmm0 + 2, gYmm0Sentinel + 2, 16) == 0;
            const bool upper1 = std::memcmp(gAfterYmm1 + 2, gYmm1Sentinel + 2, 16) == 0;
            KnownDefect(upper0 && upper1,
                        "ymm-upper native-success",
                        "ymm0 upper qwords after=" + Hex64(gAfterYmm0[2]) + "," + Hex64(gAfterYmm0[3]) +
                            " expected=" + Hex64(gYmm0Sentinel[2]) + "," + Hex64(gYmm0Sentinel[3]) +
                            "; ymm1 upper after=" + Hex64(gAfterYmm1[2]) + "," + Hex64(gAfterYmm1[3]) +
                            " expected=" + Hex64(gYmm1Sentinel[2]) + "," + Hex64(gYmm1Sentinel[3]) +
                            " (audit 05-blockers.md 5.1e: residual YMM state not restored)");
        }
        // Probe 5: same residual on the fallback path — the guest must
        // observe the caller's YMM upper halves at replay entry.
        {
            L4::SetFallbackTrampoline(reinterpret_cast<std::uint64_t>(&MinimalGuestYmm));
            auto fields = BaseFields();
            fields.Type = 0x4Eu; // force fallback
            std::array<std::byte, 0x28> descriptor = Serialize(fields);
            std::array<std::byte, 16> output{};
            std::memset(gTrampYmm0, 0, sizeof(gTrampYmm0));
            std::memset(gTrampYmm1, 0, sizeof(gTrampYmm1));
            (void)CallPackerWithYmm(reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
            const bool upper0 = std::memcmp(gTrampYmm0 + 2, gYmm0Sentinel + 2, 16) == 0;
            const bool upper1 = std::memcmp(gTrampYmm1 + 2, gYmm1Sentinel + 2, 16) == 0;
            KnownDefect(upper0 && upper1,
                        "ymm-upper fallback-entry",
                        "guest-observed ymm0 upper=" + Hex64(gTrampYmm0[2]) + "," + Hex64(gTrampYmm0[3]) +
                            " expected=" + Hex64(gYmm0Sentinel[2]) + "," + Hex64(gYmm0Sentinel[3]) +
                            " (legacy movdqu restore before jmp zeroes upper halves)");
            L4::SetFallbackTrampoline(0);
        }
    } else {
        std::cout << "probe-skip: ymm-upper (no AVX on this CPU)\n";
    }

    // Probe 6: MXCSR / x87 control state across the native-success path.
    {
        InstallRawDeps();
        L4::SetFallbackTrampoline(0);
        auto fields = BaseFields();
        std::array<std::byte, 0x28> descriptor = Serialize(fields);
        std::array<std::byte, 16> output{};
        (void)CallPackerWithFpState(reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        KnownDefect(gMxcsrAfter == gMxcsrCustom,
                    "mxcsr preserved (native-success)",
                    "mxcsr installed=" + Hex64(gMxcsrCustom) + " after=" + Hex64(gMxcsrAfter));
        KnownDefect(gX87CwAfter == gX87CwCustom,
                    "x87-cw preserved (native-success)",
                    "x87 cw installed=" + Hex64(gX87CwCustom) + " after=" + Hex64(gX87CwAfter));
    }
#endif
    std::cout << "[l4-validate] phase=known-defect-probes defects=" << gKnownDefects << " failures=" << gFailures << "\n";
}

// Env-static phases: each env is read once per process (cached static), so
// these run only in their own ctest invocation with the env preset by the
// ENVIRONMENT test property. Running them without the preset env fails
// loudly instead of silently testing the wrong path.
void PhaseImportOnlyPlan() {
    Check(std::getenv(L4::ImportOnlyEnv) != nullptr, "import-only mode requires KYTY_L4_TEST_IMPORT_ONLY in the process env");
    const std::vector<L4::ImportSlot> imports{{"synthetic_unused_nid", 0x0A7EB500u, 0x9368D50u, 0x100u, true}};
    const std::vector<L4::FunctionRange> functions{{0x135FE50u, 424u, {}, {}}};
    const std::set<std::string> libraries{"libSceAgcDriver.prx"};
    const L4::NewImportSlot freeSlot{true, 0x0A3EB700u, {}};
    const auto plan = L4::PlanRedirects(L4::SelectRedirects("descriptor_packer"), imports, functions, libraries, freeSlot);
    Check(plan.Renames.size() == 1 && plan.Renames.front().AppendsImport, "import-only: appended import still planned");
    Check(plan.Patches.size() == 1 && plan.Patches.front().Bytes.empty(), "import-only: entry patch is zero-length");
    std::cout << "[l4-validate] phase=import-only-plan failures=" << gFailures << "\n";
}

void PhaseForceFallback() {
#if !defined(__x86_64__) || defined(_WIN32)
    std::cout << "[l4-validate] phase=force-fallback SKIPPED (not x86_64 SysV)\n";
    return;
#else
    Check(std::getenv("KYTY_L4_FORCE_FALLBACK") != nullptr, "force-fallback mode requires KYTY_L4_FORCE_FALLBACK in the process env");
    InstallRawDeps();
    auto fields = BaseFields();            // a descriptor the native packer accepts
    std::array<std::byte, 0x28> descriptor = Serialize(fields);

    // With a trampoline: the guest runs even though the native packer
    // would have succeeded, and its result reaches the caller.
    L4::SetFallbackTrampoline(AddressOfGuestAbiEntryTrampoline(false));
    {
        std::array<std::byte, 16> directOutput = OutputSentinel();
        const std::uint64_t directCode = SyntheticGuestImpl(
            reinterpret_cast<std::uint64_t>(directOutput.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        const std::uint64_t callsBefore = gSynGuestCalls;
        std::array<std::byte, 16> output = OutputSentinel();
        const std::uint64_t code = L4::KytyL4DescriptorPacker(
            reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(code == directCode && output == directOutput, "force-fallback: guest result reaches caller");
        Check(gSynGuestCalls - callsBefore == 1, "force-fallback: guest ran despite native-ok descriptor");
    }

    // Without a trampoline: fail-closed sentinel, output untouched (never
    // jump to null).
    L4::SetFallbackTrampoline(0);
    {
        std::array<std::byte, 16> output = OutputSentinel();
        const std::uint64_t code = L4::KytyL4DescriptorPacker(
            reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
        Check(code == L4::DescriptorErrorUnavailable, "force-fallback without trampoline: sentinel, got=" + Hex64(code));
        Check(output == OutputSentinel(), "force-fallback without trampoline: output untouched");
    }
    std::cout << "[l4-validate] phase=force-fallback failures=" << gFailures << "\n";
#endif
}

} // namespace

int main(const int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";

    if (mode == "import-only") {
        PhaseImportOnlyPlan();
    } else if (mode == "force-fallback") {
        PhaseForceFallback();
    } else if (mode.empty()) {
        const std::vector<MatrixCase> cases = BuildMatrix();
        PhaseDirectPacker(cases);
        PhaseRangeCheckDirect();
        PhaseGuestAbiNoTrampoline(cases);
        PhaseOutUntouched(cases);
        PhaseFallbackEquivalence(cases);
        PhaseVolatilePreservation();
        PhaseKnownDefectProbes();
    } else {
        std::cerr << "unknown mode: " << mode << " (expected no arg, import-only, or force-fallback)\n";
        return 2;
    }

    std::cout << "[l4-validate] checks=" << gChecks << " failures=" << gFailures << " known-defect-probes=" << gKnownDefects << "\n";
    if (gFailures != 0) {
        std::cerr << "L4 validation tests FAILED: " << gFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "L4 validation tests passed\n";
    return 0;
}
