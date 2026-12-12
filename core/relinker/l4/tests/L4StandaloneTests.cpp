// L4-BOOT
// L4-BOOT2
// L4-RUNTIME3
#include <l4/GuestAbi.hpp>
#include <l4/NativeDescriptorPacker.hpp>
#include <l4/Redirect.hpp>
#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#if !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>
#endif

// L4-RUNTIME3: synthetic-trampoline fallback harness state. Plain C names so
// the naked test caller can reference them from inline assembly.
extern "C" {
std::uint64_t gTrampolineRdi = 0;
std::uint64_t gTrampolineRsi = 0;
std::uint64_t gTrampolineRdx = 0;
std::uint64_t gTrampolineRcx = 0;
std::uint64_t gTrampolineR8 = 0;
std::uint64_t gTrampolineXmm0 = 0;
std::uint64_t gAfterRdx = 0;
std::uint64_t gAfterRcx = 0;
std::uint64_t gAfterR8 = 0;
std::uint64_t gAfterXmm0 = 0;
}

namespace {

int failures = 0;

void Check(const bool condition, const std::string& what) {
    if (condition) return;
    std::cerr << "FAIL: " << what << "\n";
    ++failures;
}

template <typename Callable>
void CheckThrows(Callable&& callable, const std::string& what) {
    try {
        callable();
    } catch (const std::exception&) {
        return;
    }
    Check(false, what + " did not throw");
}

void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value == nullptr ? "" : value);
#else
    if (value == nullptr) unsetenv(name);
    else setenv(name, value, 1);
#endif
}

std::uint32_t ReadLe32(const std::vector<std::uint8_t>& bytes) {
    return static_cast<std::uint32_t>(bytes[0]) |
           (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) |
           (static_cast<std::uint32_t>(bytes[3]) << 24);
}

std::uint32_t gRangeType = 0;
std::int32_t gRangeField2 = 0;
std::uint64_t gObservedOutput = 0;
std::uint64_t gObservedDescriptor = 0;
std::uint64_t gObservedResult = 0;
bool gObserved = false;

void RecordingObserver(const std::uint64_t output, const std::uint64_t descriptor, const std::uint64_t result) {
    gObserved = true;
    gObservedOutput = output;
    gObservedDescriptor = descriptor;
    gObservedResult = result;
}

std::uint64_t RecordingRange(const L4::DescriptorTypeTable&, const std::uint32_t type, const std::int32_t field2) {
    gRangeType = type;
    gRangeField2 = field2;
    return 0;
}

struct FixtureTable final : L4::DescriptorTypeTable {
    L4::DescriptorTypeInfo Lookup(const std::uint16_t type) const override {
        if (type > 0x4D) throw std::invalid_argument("type");
        return {0u, 4u};
    }
};

void TestSelection() {
    Check(L4::ParseRedirectSelection("").empty(), "empty selection");
    Check(L4::ParseRedirectSelection("off").empty(), "off selection");
    Check(L4::ParseRedirectSelection("0").empty(), "zero selection");
    Check(L4::ParseRedirectSelection("descriptor_packer").size() == 1, "named selection");

    const auto all = L4::SelectRedirects("all");
    Check(all.size() == L4::RedirectEntries().size(), "all expands every entry");

    const auto explicitImport = L4::SelectRedirects("descriptor_packer@ABC123");
    Check(explicitImport.size() == 1 && explicitImport.front().ImportNid == "ABC123", "explicit import NID");

    CheckThrows([] { L4::SelectRedirects("not_a_redirect"); }, "unknown redirect");

    // The environment is controlled locally so the test does not depend on
    // (or assert about) the caller's environment.
    SetEnv(L4::RedirectEnv, nullptr);
    Check(L4::SelectRedirectsFromEnvironment().empty(), "unset environment selects nothing");
    SetEnv(L4::RedirectEnv, "descriptor_packer@ENV123");
    const auto fromEnvironment = L4::SelectRedirectsFromEnvironment();
    Check(fromEnvironment.size() == 1 && fromEnvironment.front().ImportNid == "ENV123", "environment selection");
    SetEnv(L4::RedirectEnv, "off");
    Check(L4::SelectRedirectsFromEnvironment().empty(), "off environment selects nothing");
    SetEnv(L4::RedirectEnv, nullptr);
}

void TestEncoding() {
    const auto got = L4::EncodeGotJump(0x175FE50u, 0x0A7EB500u);
    Check(got.size() == L4::GotJumpSize, "GOT jump size");
    Check(got[0] == 0xFFu && got[1] == 0x25u, "GOT jump opcode");
    Check(ReadLe32({got.begin() + 2, got.end()}) == 0x0908B6AAu, "GOT jump displacement");

    const auto jump = L4::EncodeRelativeJump(0x175FE50u, 0x9368D50u);
    Check(jump.size() == L4::RelativeJumpSize, "relative jump size");
    Check(jump[0] == 0xE9u, "relative jump opcode");
    const auto displacement = static_cast<std::int32_t>(ReadLe32({jump.begin() + 1, jump.end()}));
    Check(0x175FE50u + L4::RelativeJumpSize + static_cast<std::uint64_t>(static_cast<std::int64_t>(displacement)) == 0x9368D50u, "relative jump target");

    // Backward (negative) displacements must round-trip too.
    const auto backwardGot = L4::EncodeGotJump(0x200000u, 0x100000u);
    const auto backwardDisplacement = static_cast<std::int32_t>(ReadLe32({backwardGot.begin() + 2, backwardGot.end()}));
    Check(backwardDisplacement < 0, "GOT jump negative displacement");
    Check(0x200000u + L4::GotJumpSize + static_cast<std::uint64_t>(static_cast<std::int64_t>(backwardDisplacement)) == 0x100000u, "GOT jump negative target");
    const auto backwardJump = L4::EncodeRelativeJump(0x200000u, 0x100000u);
    const auto backwardJumpDisplacement = static_cast<std::int32_t>(ReadLe32({backwardJump.begin() + 1, backwardJump.end()}));
    Check(backwardJumpDisplacement < 0, "relative jump negative displacement");
    Check(0x200000u + L4::RelativeJumpSize + static_cast<std::uint64_t>(static_cast<std::int64_t>(backwardJumpDisplacement)) == 0x100000u, "relative jump negative target");

    CheckThrows([] { L4::EncodeGotJump(0x1000u, 0x100000000u); }, "out of range GOT jump");
}

void TestPlanning() {
    const std::vector<L4::ImportSlot> imports{{"synthetic_unused_nid", 0x0A7EB500u, 0x9368D50u, 0x100u, true}};
    const std::vector<L4::FunctionRange> functions{{0x135FE50u, 424u, {}, {}}};
    const std::set<std::string> libraries{"libSceAgcDriver.prx"};

    const auto plan = L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), imports, functions, libraries);
    Check(plan.Renames.size() == 1, "plan renames one import");
    Check(plan.Renames.front().OldNid == "synthetic_unused_nid" && plan.Renames.front().NewSymbol == "KytyL4DescriptorPacker", "plan rename content");
    Check(plan.Renames.front().NativeLibrary == "libSceAgcDriver.prx", "plan rename library");
    Check(plan.Patches.size() == 1, "plan patches one entry");
    Check(plan.Patches.front().FunctionVa == 0x135FE50u && plan.Patches.front().TargetVa == 0x0A7EB500u, "plan patch addresses");
    Check(plan.Patches.front().Bytes == L4::EncodeGotJump(0x135FE50u, 0x0A7EB500u), "plan patch bytes");
    Check(plan.Patches.front().ImportIndex == plan.Renames.front().ImportIndex, "plan patch pairs with rename");
    Check(plan.Counts.StaticallyRedirectedCalls == 1 && plan.Counts.GuestMemoryDependenciesRemoved == 1, "plan counts");

    // Library matching is normalized by stem and case.
    const std::set<std::string> normalizedLibrary{"libSceAgcDriver.sprx"};
    const auto normalized = L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), imports, functions, normalizedLibrary);
    Check(normalized.Patches.size() == 1 && normalized.Renames.front().NativeLibrary == "libSceAgcDriver.sprx", "library name normalized");

    auto referenced = imports;
    referenced.front().Unused = false;
    Check(L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), referenced, functions, libraries).Patches.empty(), "referenced import is refused");

    // A second slot with the same NID that is still referenced blocks repurposing the first.
    auto splitNid = imports;
    splitNid.push_back({"synthetic_unused_nid", 0x0A7EB508u, 0x9368D58u, 0x120u, false});
    Check(L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), splitNid, functions, libraries).Patches.empty(), "partially referenced NID is refused");

    Check(L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), imports, functions, {}).Patches.empty(), "missing library is refused");

    Check(L4::PlanRedirects(L4::SelectRedirects("descriptor_packer"), imports, functions, libraries).Patches.empty(), "missing import NID is refused");

    // L4-DIAG: the append strategy adds a new import at a validated GOT slot.
    const L4::NewImportSlot freeSlot{true, 0x0A3EB700u, {}};
    const auto appended = L4::PlanRedirects(L4::SelectRedirects("descriptor_packer"), imports, functions, libraries, freeSlot);
    Check(appended.Renames.size() == 1 && appended.Renames.front().AppendsImport, "append strategy renames a new import");
    Check(appended.Patches.size() == 1 && appended.Patches.front().TargetVa == 0x0A3EB700u, "append strategy targets the new GOT slot");
    Check(appended.Patches.front().ImportIndex == imports.size(), "append import index is the sentinel");
    Check(appended.Patches.front().Bytes == L4::EncodeGotJump(0x135FE50u, 0x0A3EB700u), "append patch bytes");
    const L4::NewImportSlot noFreeSlot{false, 0, "no linker fill"};
    const auto noAppend = L4::PlanRedirects(L4::SelectRedirects("descriptor_packer"), imports, functions, libraries, noFreeSlot);
    Check(noAppend.Patches.empty() && !noAppend.Diagnostics.empty(), "append without a free slot is refused");

    // L4-DIAG: RangeKnown separates "no range" from a genuinely empty range.
    const std::vector<L4::FunctionRange> unknownRange{{0x135FE50u, 0u, {}, {}, false, {}}};
    Check(L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), imports, unknownRange, libraries).Patches.empty(), "unknown range is refused");

    Check(L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), imports, {}, libraries).Patches.empty(), "missing function is refused");

    Check(L4::PlanRedirects(L4::SelectRedirects(""), imports, functions, libraries).Patches.empty(), "disabled selection plans nothing");

    const std::vector<L4::FunctionRange> tiny{{0x135FE50u, 5u, {}, {}}};
    Check(L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), imports, tiny, libraries).Patches.empty(), "tiny function is refused");

    // Exactly the 6 bytes the GOT jump needs is accepted.
    const std::vector<L4::FunctionRange> exact{{0x135FE50u, L4::GotJumpSize, {}, {}}};
    Check(L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), imports, exact, libraries).Patches.size() == 1, "exactly six byte function is accepted");

    const std::vector<L4::FunctionRange> fingerprinted{{0x135FE50u, 424u, {0x55u, 0x48u}, {0x55u, 0x48u}}};
    Check(L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), imports, fingerprinted, libraries).Patches.size() == 1, "matching fingerprint is accepted");

    const std::vector<L4::FunctionRange> mismatched{{0x135FE50u, 424u, {0x55u, 0x49u}, {0x55u, 0x48u}}};
    Check(L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), imports, mismatched, libraries).Patches.empty(), "mismatched fingerprint is refused");

    // NeedsImportSlot=false is a documented refusal, never a silent success.
    const auto noSlot = L4::PlanRedirects(L4::SelectRedirects("default_noop_callback@ABC"), imports, functions, libraries);
    Check(noSlot.Patches.empty() && noSlot.Renames.empty() && !noSlot.Diagnostics.empty(), "entry without import slot is refused");

    // Multiple requests: the packer applies, the noop is refused, and the
    // second use of the same import is refused.
    const std::vector<L4::ImportSlot> twoImports{
        {"synthetic_unused_nid", 0x0A7EB500u, 0x9368D50u, 0x100u, true},
        {"synthetic_unused_nid2", 0x0A7EB508u, 0x9368D58u, 0x120u, true}};
    const std::vector<L4::FunctionRange> twoFunctions{
        {0x135FE50u, 424u, {}, {}},
        {0x12D0u, 1u, {}, {}}};
    const auto multiple = L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid,default_noop_callback@synthetic_unused_nid2"), twoImports, twoFunctions, libraries);
    Check(multiple.Patches.size() == 1 && multiple.Renames.size() == 1, "multiple requests apply only the supported one");
    const auto duplicate = L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid,descriptor_packer@synthetic_unused_nid"), imports, functions, libraries);
    Check(duplicate.Patches.size() == 1, "same import is used at most once");
}

void TestDescriptorPacker() {
    std::array<std::uint64_t, 0x4E> typeIndex{};
    typeIndex[1] = 0;
    typeIndex[2] = 0x40;
    std::array<std::uint8_t, 0x40 * 10> entries{};
    entries[3] = 4;
    const L4::RawDescriptorTypeTable raw(typeIndex, entries);
    Check(raw.Lookup(1).Derived == 4, "raw table derived size");
    Check(raw.Lookup(2).Derived == 0, "raw table out of range index");
    CheckThrows([&] { raw.Lookup(0x100); }, "raw table type outside index");

    const FixtureTable types;
    // field2 = 0 selects no field2 class mask, isolating the packing checks.
    L4::DescriptorFields descriptor{0x8000u, 0x11223344u, 0x0u, 4u, 0x10u, 1u, 0u, 1u};
    L4::PackedDescriptor packed{};
    Check(L4::NativeDescriptorPacker(descriptor, packed, types, L4::NativeDescriptorRangeCheck) == L4::DescriptorOk, "packer success");
    Check(packed.Word0 == 0x00008000u, "packed word0");
    Check(packed.Word1 == 0x00040000u, "packed word1");
    Check(packed.Word2 == 0x11223344u, "packed word2");
    Check(packed.Word3 == 0x10001000u, "packed word3");

    descriptor.Flags = 1u;
    Check(L4::NativeDescriptorPacker(descriptor, packed, types, L4::NativeDescriptorRangeCheck) == L4::DescriptorOk, "packer flag success");
    Check(packed.Word1 == 0x80040000u && packed.Word3 == 0x10E01000u, "packer flag bits");

    descriptor.Flags = 0u;
    descriptor.Type = 0x4Eu;
    Check(L4::NativeDescriptorPacker(descriptor, packed, types, L4::NativeDescriptorRangeCheck) == L4::DescriptorErrorType, "packer type error");

    descriptor.Type = 1u;
    descriptor.Size = 2u;
    Check(L4::NativeDescriptorPacker(descriptor, packed, types, L4::NativeDescriptorRangeCheck) == L4::DescriptorErrorAlignment, "packer size error");

    descriptor.Size = 0x10u;
    descriptor.Stride = 2u;
    Check(L4::NativeDescriptorPacker(descriptor, packed, types, L4::NativeDescriptorRangeCheck) == L4::DescriptorErrorStride, "packer stride error");

    descriptor.Stride = 4u;
    descriptor.Base = 0u;
    Check(L4::NativeDescriptorPacker(descriptor, packed, types, L4::NativeDescriptorRangeCheck) == L4::DescriptorErrorNullBase, "packer null base");

    descriptor.Base = 0x8001u;
    Check(L4::NativeDescriptorPacker(descriptor, packed, types, L4::NativeDescriptorRangeCheck) == L4::DescriptorErrorAlignment, "packer base alignment");

    // The range check receives the descriptor type and field2, not the range
    // size; flags only change whether the base alignment check runs.
    descriptor.Base = 0u;
    descriptor.Flags = 2u;
    Check(L4::NativeDescriptorPacker(descriptor, packed, types, RecordingRange) == L4::DescriptorOk, "packer flag2 skips base alignment");
    Check(gRangeType == descriptor.Type && gRangeField2 == static_cast<std::int32_t>(descriptor.Field2), "packer range arguments");
    descriptor.Base = 0x8000u;
    Check(L4::NativeDescriptorPacker(descriptor, packed, types, RecordingRange) == L4::DescriptorOk, "packer flag2 nonzero base");
    Check(gRangeType == descriptor.Type && gRangeField2 == static_cast<std::int32_t>(descriptor.Field2), "packer range arguments with base");

    descriptor.Flags = 0u;
    descriptor.Base = 0x8000u;
    const auto rangeFailure = [](const L4::DescriptorTypeTable&, std::uint32_t, std::int32_t) -> std::uint64_t { return 0x1234u; };
    Check(L4::NativeDescriptorPacker(descriptor, packed, types, rangeFailure) == 0x1234u, "packer range failure propagates");
}

void TestRangeCheck() {
    std::array<std::uint64_t, 0xB7> typeIndex{};
    typeIndex[1] = 0;    // bit 0
    typeIndex[2] = 3;    // bit 3, present in the class-5 mask
    typeIndex[3] = 0x40; // raw > 0x3C
    const std::array<std::uint8_t, 0x40 * 10> entries{};
    const L4::RawDescriptorTypeTable table(typeIndex, entries);

    Check(L4::NativeDescriptorRangeCheck(table, 1, 0) == L4::DescriptorOk, "range check accepts class 0");
    Check(L4::NativeDescriptorRangeCheck(table, 1, 5) == L4::DescriptorErrorRangeMask, "range check rejects a type bit absent from the class-5 mask");
    Check(L4::NativeDescriptorRangeCheck(table, 2, 5) == L4::DescriptorOk, "range check accepts a type bit present in the class-5 mask");
    Check(L4::NativeDescriptorRangeCheck(table, 1, 5u << 3u) == L4::DescriptorErrorRangeMask, "range check reads field2 bits 3..5");
    Check(L4::NativeDescriptorRangeCheck(table, 1, 5u << 9u) == L4::DescriptorErrorRangeMask, "range check reads field2 bits 9..11");
    Check(L4::NativeDescriptorRangeCheck(table, 3, 0) == L4::DescriptorErrorRangeRaw, "range check raw bound");
    Check(L4::NativeDescriptorRangeCheck(table, 0xB7, 0) == L4::DescriptorErrorRangeType, "range check type bound");
}

void TestGuestAbi() {
    const FixtureTable types;
    L4::InstallGuestAbiDependencies({&types, L4::NativeDescriptorRangeCheck, L4::DefaultGuestMemoryOps()});

    std::array<std::byte, 0x28> descriptor{};
    const auto store = [&](const std::size_t offset, const std::uint64_t value, const std::size_t bytes) {
        std::memcpy(descriptor.data() + offset, &value, bytes);
    };
    store(0x00, 0x8000u, 8);
    store(0x08, 0x11223344u | (std::uint64_t{1u} << 32u), 8); // field1 low dword, type 1 at +0x0C
    store(0x10, 0x0u, 4);
    store(0x14, 4u, 4);
    store(0x18, 0x10u, 8);
    store(0x20, 1u, 8);
    store(0x24, 0u, 1);

    std::array<std::byte, 16> output{};
    const auto result = L4::KytyL4DescriptorPacker(reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data()));
    Check(result == L4::DescriptorOk, "guest ABI entry success");
    L4::PackedDescriptor expected{};
    L4::DescriptorFields fields{0x8000u, 0x11223344u, 0x0u, 4u, 0x10u, 1u, 0u, 1u};
    Check(L4::NativeDescriptorPacker(fields, expected, types, L4::NativeDescriptorRangeCheck) == L4::DescriptorOk, "guest ABI reference pack");
    std::array<std::byte, 16> expectedBytes{};
    std::memcpy(expectedBytes.data() + 0, &expected.Word0, 4);
    std::memcpy(expectedBytes.data() + 4, &expected.Word1, 4);
    std::memcpy(expectedBytes.data() + 8, &expected.Word2, 4);
    std::memcpy(expectedBytes.data() + 12, &expected.Word3, 4);
    Check(output == expectedBytes, "guest ABI output bytes");

    // The observer sees the raw guest arguments and the return code.
    L4::InstallGuestAbiDependencies({&types, L4::NativeDescriptorRangeCheck, L4::DefaultGuestMemoryOps(), RecordingObserver});
    Check(L4::KytyL4DescriptorPacker(reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data())) == L4::DescriptorOk, "guest ABI with observer");
    Check(gObserved && gObservedOutput == reinterpret_cast<std::uint64_t>(output.data()) &&
          gObservedDescriptor == reinterpret_cast<std::uint64_t>(descriptor.data()) && gObservedResult == L4::DescriptorOk,
          "observer receives arguments and result");

    // No type table installed: fail closed with the documented sentinel.
    L4::InstallGuestAbiDependencies({});
    Check(L4::KytyL4DescriptorPacker(reinterpret_cast<std::uint64_t>(output.data()), reinterpret_cast<std::uint64_t>(descriptor.data())) == L4::DescriptorErrorUnavailable, "guest ABI fails closed without a type table");
    L4::InstallGuestAbiDependencies({&types, L4::NativeDescriptorRangeCheck, L4::DefaultGuestMemoryOps()});
}

// L4-RUNTIME3: fallback harness. A synthetic trampoline (generated machine
// code) records the registers it sees and returns 0x1234. The naked caller
// loads sentinels into the volatile registers the guest packer preserves on
// its early error path, calls the entry with a descriptor whose type fails the
// native gate (so the entry must fall back), and captures the registers after
// the call. It proves: the trampoline ran, RSP was restored (the trampoline's
// ret returns to the caller), RDI/RSI are the original arguments, and the
// volatile registers survive both the fallback and the native success path.
#if defined(__x86_64__) && !defined(_WIN32)

extern "C" __attribute__((naked)) std::uint64_t CallPackerWithSentinels(std::uint64_t, std::uint64_t) {
    __asm__ volatile(
        "pushq %rbp\n\t"
        "movl $0xdeadbeef, %edx\n\t"
        "movl $0xcafebabe, %ecx\n\t"
        "movl $0x8badf00d, %r8d\n\t"
        "movl $0x12345678, %eax\n\t"
        "movd %eax, %xmm0\n\t"
        "call KytyL4DescriptorPacker\n\t"
        "movq %rax, %r9\n\t"
        "movq %rdx, gAfterRdx(%rip)\n\t"
        "movq %rcx, gAfterRcx(%rip)\n\t"
        "movq %r8, gAfterR8(%rip)\n\t"
        "movq %xmm0, %rax\n\t"
        "movq %rax, gAfterXmm0(%rip)\n\t"
        "movq %r9, %rax\n\t"
        "popq %rbp\n\t"
        "ret\n\t");
}

std::uint64_t BuildSyntheticTrampoline() {
    auto* page = static_cast<std::uint8_t*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (page == MAP_FAILED) return 0;
    std::vector<std::uint8_t> code;
    const auto store = [&](void* slot, std::initializer_list<std::uint8_t> bytes) {
        code.push_back(0x48);
        code.push_back(0xb8); // movabs $slot, %rax
        const auto address = reinterpret_cast<std::uint64_t>(slot);
        for (unsigned i = 0; i < 8; ++i) code.push_back(static_cast<std::uint8_t>(address >> (8u * i)));
        code.insert(code.end(), bytes);
    };
    store(&gTrampolineRdi, {0x48, 0x89, 0x38});   // mov %rdi,(%rax)
    store(&gTrampolineRsi, {0x48, 0x89, 0x30});   // mov %rsi,(%rax)
    store(&gTrampolineRdx, {0x48, 0x89, 0x10});   // mov %rdx,(%rax)
    store(&gTrampolineRcx, {0x48, 0x89, 0x08});   // mov %rcx,(%rax)
    store(&gTrampolineR8,  {0x4c, 0x89, 0x00});   // mov %r8,(%rax)
    store(&gTrampolineXmm0, {0x66, 0x0f, 0xd6, 0x00}); // movq %xmm0,(%rax)
    code.insert(code.end(), {0xb8, 0x34, 0x12, 0x00, 0x00, 0xc3}); // mov $0x1234,%eax; ret
    std::memcpy(page, code.data(), code.size());
    if (mprotect(page, 4096, PROT_READ | PROT_EXEC) != 0) return 0;
    return reinterpret_cast<std::uint64_t>(page);
}

void TestFallbackTrampoline() {
    const FixtureTable types;
    L4::InstallGuestAbiDependencies({&types, L4::NativeDescriptorRangeCheck, L4::DefaultGuestMemoryOps()});
    const std::uint64_t trampoline = BuildSyntheticTrampoline();
    Check(trampoline != 0, "synthetic trampoline built");
    if (trampoline == 0) return;
    L4::SetFallbackTrampoline(trampoline);

    std::array<std::byte, 0x28> descriptor{};
    std::array<std::byte, 16> output{};
    const std::uint32_t badType = 0x4Eu;
    std::memcpy(descriptor.data() + 0x0C, &badType, sizeof(badType));
    const auto out = reinterpret_cast<std::uint64_t>(output.data());
    const auto desc = reinterpret_cast<std::uint64_t>(descriptor.data());

    gTrampolineRdi = gTrampolineRsi = gTrampolineRdx = gTrampolineRcx = gTrampolineR8 = gTrampolineXmm0 = 0;
    gAfterRdx = gAfterRcx = gAfterR8 = gAfterXmm0 = 0;
    Check(CallPackerWithSentinels(out, desc) == 0x1234u, "fallback returns the trampoline value");
    Check(gTrampolineRdi == out && gTrampolineRsi == desc, "fallback preserves rdi/rsi");
    Check(gTrampolineRdx == 0xdeadbeefu && gTrampolineRcx == 0xcafebabeu &&
          gTrampolineR8 == 0x8badf00du && gTrampolineXmm0 == 0x12345678u,
          "fallback restores volatile registers before replay");
    Check(gAfterRdx == 0xdeadbeefu && gAfterRcx == 0xcafebabeu &&
          gAfterR8 == 0x8badf00du && gAfterXmm0 == 0x12345678u,
          "fallback leaves volatile registers intact for the caller");

    // Native success path: same preservation, output written, RAX = 0.
    std::array<std::byte, 0x28> good{};
    const auto store = [&](const std::size_t offset, const std::uint64_t value, const std::size_t bytes) {
        std::memcpy(good.data() + offset, &value, bytes);
    };
    store(0x00, 0x8000u, 8);
    store(0x08, 0x11223344u | (std::uint64_t{1u} << 32u), 8);
    store(0x10, 0x0u, 4);
    store(0x14, 4u, 4);
    store(0x18, 0x10u, 8);
    store(0x20, 1u, 8);
    store(0x24, 0u, 1);
    gAfterRdx = gAfterRcx = gAfterR8 = gAfterXmm0 = 0;
    Check(CallPackerWithSentinels(out, reinterpret_cast<std::uint64_t>(good.data())) == L4::DescriptorOk, "native success returns zero");
    Check(gAfterRdx == 0xdeadbeefu && gAfterRcx == 0xcafebabeu &&
          gAfterR8 == 0x8badf00du && gAfterXmm0 == 0x12345678u,
          "native success preserves volatile registers");

    L4::SetFallbackTrampoline(0);
    munmap(reinterpret_cast<void*>(trampoline), 4096);
}

#endif

void TestCounters() {
    L4::ResetCounts();
    L4::NoteNativeEngineFunctionExecuted();
    L4::NoteNativeEngineFunctionExecuted();
    L4::AddStaticallyRedirectedCalls(3);
    L4::AddGuestMemoryDependenciesRemoved(4);
    const auto counts = L4::SnapshotCounts();
    Check(counts.NativeEngineFunctionsExecuted == 2, "counter native functions");
    Check(counts.StaticallyRedirectedCalls == 3, "counter redirected calls");
    Check(counts.Pm4PacketsEliminated == 0, "counter PM4");
    Check(counts.GuestMemoryDependenciesRemoved == 4, "counter memory dependencies");
    Check(L4::FormatCounts(counts).find("statically_redirected_calls=3") != std::string::npos, "counter format");

    L4::NativeDefaultNoopCallback(nullptr);
    Check(L4::SnapshotCounts().NativeEngineFunctionsExecuted == 3, "noop callback counts");
    L4::ResetCounts();
}

void PrintDryRun() {
    const std::vector<L4::ImportSlot> imports{{"synthetic_unused_nid", 0x0A7EB500u, 0x9368D50u, 0x100u, true}};
    const std::vector<L4::FunctionRange> functions{{0x135FE50u, 424u, {}, {}}};
    const std::set<std::string> libraries{"libSceAgcDriver.prx"};
    const auto plan = L4::PlanRedirects(L4::SelectRedirects("descriptor_packer@synthetic_unused_nid"), imports, functions, libraries);
    std::cout << "dry-run (synthetic fixture, KYTY_L4_REDIRECT=descriptor_packer@synthetic_unused_nid)\n";
    for (const auto& rename : plan.Renames)
        std::cout << "  rename import[" << rename.ImportIndex << "]: " << rename.OldNid << " -> " << rename.NewSymbol << " (" << rename.NativeLibrary << ")\n";
    for (const auto& patch : plan.Patches) {
        std::cout << "  patch " << patch.Description << " bytes=";
        for (const auto byte : patch.Bytes) std::cout << std::hex << static_cast<int>(byte) << " ";
        std::cout << std::dec << "\n";
    }
    for (const auto& diagnostic : plan.Diagnostics) std::cout << "  " << diagnostic << "\n";
    std::cout << "  " << L4::FormatCounts(plan.Counts) << "\n";
}

}

int main() {
    TestSelection();
    TestEncoding();
    TestPlanning();
    TestDescriptorPacker();
    TestRangeCheck();
    TestGuestAbi();
#if defined(__x86_64__) && !defined(_WIN32)
    TestFallbackTrampoline();
#endif
    TestCounters();
    PrintDryRun();
    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "L4 standalone tests passed\n";
    return 0;
}
