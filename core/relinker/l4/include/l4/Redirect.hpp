// L4-BOOT
// L4-BOOT2
#ifndef L4_REDIRECT_HPP
#define L4_REDIRECT_HPP

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace L4 {

inline constexpr char RedirectEnv[] = "KYTY_L4_REDIRECT";

struct RedirectEntry {
    std::string_view Name;
    std::uint64_t GuestVa;
    // Recorded size from the contract snapshot (DB/Ghidra). The relinker uses
    // the size it derives from .eh_frame/dynsym; this value is documentation
    // and a cross-check only, never the patch bound.
    std::size_t GuestSize;
    std::string_view NativeSymbol;
    std::string_view NativeLibrary;
    bool NeedsImportSlot;
    // Version fingerprint of the function entry. Empty means "no fingerprint
    // available in this build"; production fills it from the private DB build
    // identity. Dump bytes must not enter the repository.
    std::string_view ExpectedPrefix{};
};

const std::vector<RedirectEntry>& RedirectEntries();

struct RedirectRequest {
    const RedirectEntry* Entry;
    std::string ImportNid;
};

std::vector<std::string> ParseRedirectSelection(std::string_view value);
std::vector<RedirectRequest> SelectRedirects(std::string_view value);
std::vector<RedirectRequest> SelectRedirectsFromEnvironment();

struct ImportSlot {
    std::string Nid;
    std::uint64_t GotAddress;
    std::uint64_t PltAddress;
    std::uint64_t RelocationTableOffset;
    bool Unused;
};

struct FunctionRange {
    std::uint64_t Address;
    std::uint64_t Size;
    std::vector<std::uint8_t> EntryBytes;
    std::vector<std::uint8_t> ExpectedPrefix;
};

struct SymbolRename {
    std::size_t ImportIndex;
    std::string OldNid;
    std::string NewSymbol;
    // Canonical spelling of the needed library that provides NewSymbol, as it
    // appears in the executable's DT_NEEDED list (normalized match). Empty
    // when the redirect entry names no native library.
    std::string NativeLibrary;
};

struct EntryPatch {
    std::uint64_t FunctionVa;
    std::uint64_t TargetVa;
    std::vector<std::uint8_t> Bytes;
    std::string Description;
    // Pairs this patch with RedirectPlan::Renames[ImportIndex]. A caller must
    // apply the rename and the patch together or neither.
    std::size_t ImportIndex = 0;
};

struct RedirectCounts {
    std::uint64_t NativeEngineFunctionsExecuted;
    std::uint64_t StaticallyRedirectedCalls;
    std::uint64_t Pm4PacketsEliminated;
    std::uint64_t GuestMemoryDependenciesRemoved;
};

struct RedirectPlan {
    std::vector<SymbolRename> Renames;
    std::vector<EntryPatch> Patches;
    std::vector<std::string> Diagnostics;
    RedirectCounts Counts;
};

RedirectPlan PlanRedirects(
    const std::vector<RedirectRequest>& requests,
    const std::vector<ImportSlot>& imports,
    const std::vector<FunctionRange>& functions,
    const std::set<std::string>& availableLibraries);

constexpr std::size_t GotJumpSize = 6;
constexpr std::size_t RelativeJumpSize = 5;

std::vector<std::uint8_t> EncodeGotJump(std::uint64_t functionVa, std::uint64_t gotAddress);
std::vector<std::uint8_t> EncodeRelativeJump(std::uint64_t fromVa, std::uint64_t toVa);

void AddStaticallyRedirectedCalls(std::uint64_t count);
void AddGuestMemoryDependenciesRemoved(std::uint64_t count);
void NoteNativeEngineFunctionExecuted();
RedirectCounts SnapshotCounts();
void ResetCounts();

std::string FormatCounts(const RedirectCounts& counts);

}

#endif
