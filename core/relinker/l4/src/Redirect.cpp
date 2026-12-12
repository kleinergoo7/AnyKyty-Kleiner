// L4-BOOT
// L4-BOOT2
// L4-RUNTIME5
// L4-RUNTIME6
#include <l4/Redirect.hpp>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace L4 {

namespace {

// L4-RUNTIME2: GuestVa is the *relinker input* (eboot) VA, the address space
// the L4 hook plans in. The database/Ghidra and runtime (fixed-base Linux
// output) VA is 0x400000 higher: the relinker places the lowest eboot load at
// its 0x400000 fixed base (LinuxElfPatcher/ProgramHeaderLayoutBuilder). The
// descriptor packer is therefore input 0x135FE50 == DB/runtime 0x175FE50.
// Planning at the DB VA patched an unrelated function at runtime 0x1B5FE50
// (observed wave-20 run 0x70726f681a: the native entry was called, dependency
// install failed, and the guest died in sceAgcDcbSetFlip).
const std::vector<RedirectEntry> kEntries{
    {"default_noop_callback", 0x12D0u, 1u, "KytyL4DefaultNoopCallback", "", false},
    {"descriptor_packer", 0x135FE50u, 424u, "KytyL4DescriptorPacker", "libSceAgcDriver.prx", true},
};

// L4-RUNTIME5: KYTY_L4_TEST_IMPORT_ONLY=1 keeps the rename/import append but
// plans a zero-length entry patch, so the entry stays original while the
// import mechanics (new JUMP_SLOT, PLT growth, GOT relocation) are exercised.
// It is the Run C control when the forced-fallback run still terminates.
bool ImportOnlyEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv(ImportOnlyEnv);
        return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

std::atomic<std::uint64_t> gNativeEngineFunctionsExecuted{0};
std::atomic<std::uint64_t> gStaticallyRedirectedCalls{0};
std::atomic<std::uint64_t> gPm4PacketsEliminated{0};
std::atomic<std::uint64_t> gGuestMemoryDependenciesRemoved{0};

std::string Trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n,");
    if (first == std::string_view::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n,");
    return std::string(text.substr(first, last - first + 1));
}

std::string Lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](const unsigned char character) { return static_cast<char>(std::tolower(character)); });
    return value;
}

std::string LibraryStem(std::string name) {
    name = Lower(std::move(name));
    const auto slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name.erase(0, slash + 1);
    for (const std::string_view suffix : {".debug_prx", ".suprx", ".sprx", ".prx"})
        if (name.ends_with(suffix)) { name.resize(name.size() - suffix.size()); break; }
    return name;
}

// Returns the spelling of the needed library that provides `requested`, or an
// empty string when the executable does not depend on it. Suffix and case are
// normalized so a table written as "libSceAgcDriver.prx" matches a DT_NEEDED
// entry written as "libSceAgcDriver.sprx" or with different case.
std::string MatchLibrary(const std::string& requested, const std::set<std::string>& available) {
    if (requested.empty()) return {};
    if (available.contains(requested)) return requested;
    const std::string wanted = LibraryStem(requested);
    for (const auto& library : available)
        if (LibraryStem(library) == wanted) return library;
    return {};
}

}

const std::vector<RedirectEntry>& RedirectEntries() {
    return kEntries;
}

std::vector<std::string> ParseRedirectSelection(const std::string_view value) {
    std::vector<std::string> names;
    std::size_t begin = 0;
    while (begin <= value.size()) {
        const auto end = std::min(value.find_first_of(", ", begin), value.size());
        const auto token = Trim(value.substr(begin, end - begin));
        if (!token.empty()) names.push_back(token);
        begin = end + 1;
    }
    if (names.size() == 1 && (names.front() == "0" || names.front() == "off")) return {};
    return names;
}

std::vector<RedirectRequest> SelectRedirects(const std::string_view value) {
    const auto names = ParseRedirectSelection(value);
    std::vector<RedirectRequest> requests;
    for (const auto& name : names) {
        if (name == "all") {
            for (const auto& entry : kEntries) requests.push_back({&entry, {}});
            continue;
        }
        const auto at = name.find('@');
        const std::string lookup = at == std::string::npos ? name : name.substr(0, at);
        const std::string importNid = at == std::string::npos ? std::string{} : name.substr(at + 1);
        const auto found = std::find_if(kEntries.begin(), kEntries.end(), [&](const RedirectEntry& entry) { return entry.Name == lookup; });
        if (found == kEntries.end()) throw std::invalid_argument("unknown L4 redirect: " + lookup);
        requests.push_back({&*found, importNid});
    }
    return requests;
}

std::vector<RedirectRequest> SelectRedirectsFromEnvironment() {
    const char* value = std::getenv(RedirectEnv);
    if (value == nullptr) return {};
    return SelectRedirects(value);
}

std::vector<std::uint8_t> EncodeGotJump(const std::uint64_t functionVa, const std::uint64_t gotAddress) {
    const auto displacement = static_cast<std::int64_t>(gotAddress) - static_cast<std::int64_t>(functionVa + GotJumpSize);
    if (displacement < std::numeric_limits<std::int32_t>::min() || displacement > std::numeric_limits<std::int32_t>::max())
        throw std::invalid_argument("L4 GOT jump exceeds rel32 range");
    const auto raw = static_cast<std::uint32_t>(displacement);
    return {0xffu, 0x25u,
            static_cast<std::uint8_t>(raw),
            static_cast<std::uint8_t>(raw >> 8),
            static_cast<std::uint8_t>(raw >> 16),
            static_cast<std::uint8_t>(raw >> 24)};
}

std::vector<std::uint8_t> EncodeRelativeJump(const std::uint64_t fromVa, const std::uint64_t toVa) {
    const auto displacement = static_cast<std::int64_t>(toVa) - static_cast<std::int64_t>(fromVa + RelativeJumpSize);
    if (displacement < std::numeric_limits<std::int32_t>::min() || displacement > std::numeric_limits<std::int32_t>::max())
        throw std::invalid_argument("L4 relative jump exceeds rel32 range");
    const auto raw = static_cast<std::uint32_t>(displacement);
    return {0xe9u,
            static_cast<std::uint8_t>(raw),
            static_cast<std::uint8_t>(raw >> 8),
            static_cast<std::uint8_t>(raw >> 16),
            static_cast<std::uint8_t>(raw >> 24)};
}

RedirectPlan PlanRedirects(
    const std::vector<RedirectRequest>& requests,
    const std::vector<ImportSlot>& imports,
    const std::vector<FunctionRange>& functions,
    const std::set<std::string>& availableLibraries,
    const NewImportSlot& newImport) {
    RedirectPlan plan{};
    std::set<std::size_t> usedImports;
    for (const auto& request : requests) {
        const RedirectEntry& entry = *request.Entry;
        const auto function = std::find_if(functions.begin(), functions.end(), [&](const FunctionRange& range) { return range.Address == entry.GuestVa; });
        if (function == functions.end() || !function->RangeKnown) {
            plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": target VA 0x" + [&] {
                std::ostringstream text;
                text << std::hex << entry.GuestVa;
                return text.str();
            }() + " has no derived function range in .eh_frame/dynsym");
            continue;
        }
        if (!entry.NeedsImportSlot) {
            plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": entry has no import slot; a cell-value patch is not implemented in L4-BOOT");
            continue;
        }
        if (!function->ExpectedPrefix.empty() &&
            (function->EntryBytes.size() < function->ExpectedPrefix.size() ||
             !std::equal(function->ExpectedPrefix.begin(), function->ExpectedPrefix.end(), function->EntryBytes.begin()))) {
            plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": entry bytes do not match the version fingerprint");
            continue;
        }
        if (function->Size < GotJumpSize) {
            plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": target is " + std::to_string(function->Size) + " bytes, needs at least " + std::to_string(GotJumpSize));
            continue;
        }
        const std::string nativeLibrary = MatchLibrary(std::string(entry.NativeLibrary), availableLibraries);
        if (!entry.NativeLibrary.empty() && nativeLibrary.empty()) {
            plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": native library " + std::string(entry.NativeLibrary) + " is not in the needed library set");
            continue;
        }
        const std::string wantedImport = !request.ImportNid.empty() ? request.ImportNid : std::string{};
        if (wantedImport.empty()) {
            // L4-DIAG: append a brand-new JUMP_SLOT import instead of
            // repurposing an existing one. The pipeline supplies a GOT slot it
            // has validated as unreferenced; without one this is a refusal.
            if (!newImport.Available) {
                plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name)
                    + ": no import NID supplied and no free GOT slot for a new import"
                    + (newImport.Diagnostic.empty() ? std::string{} : ": " + newImport.Diagnostic));
                continue;
            }
            // L4-RUNTIME6: the import list's own invariants. The pipeline owns
            // the image-level checks (the slot is no PLT stub target, no table
            // hole and no code reference); here the slot must be a real
            // 8-byte address that is distinct from, and not interleaved with,
            // the existing PLT GOT entries.
            if (newImport.GotAddress == 0 || (newImport.GotAddress & 7u) != 0) {
                plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": new GOT slot is not a valid 8-byte address");
                continue;
            }
            if (std::any_of(imports.begin(), imports.end(), [&](const ImportSlot& slot) { return slot.GotAddress == newImport.GotAddress; })) {
                plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": new GOT slot collides with an existing import");
                continue;
            }
            if (!imports.empty()) {
                const auto [lowest, highest] = std::minmax_element(imports.begin(), imports.end(), [](const ImportSlot& left, const ImportSlot& right) { return left.GotAddress < right.GotAddress; });
                if (newImport.GotAddress > lowest->GotAddress && newImport.GotAddress < highest->GotAddress) {
                    plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": new GOT slot interleaves the existing PLT GOT table");
                    continue;
                }
            }
            std::vector<std::uint8_t> bytes;
            try {
                bytes = EncodeGotJump(entry.GuestVa, newImport.GotAddress);
            } catch (const std::exception& error) {
                plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": " + error.what());
                continue;
            }
            const bool importOnly = ImportOnlyEnabled();
            if (importOnly) bytes.clear();
            const auto importIndex = imports.size();
            if (!usedImports.insert(importIndex).second) {
                plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": new import slot is already used by another redirect");
                continue;
            }
            plan.Renames.push_back({importIndex, {}, std::string(entry.NativeSymbol), nativeLibrary, true});
            std::ostringstream description;
            description << "L4 " << entry.Name << ": 0x" << std::hex << entry.GuestVa
                        << " -> NEW GOT 0x" << newImport.GotAddress << " (" << entry.NativeSymbol << ")"
                        << (importOnly ? " [import-only: entry not patched]" : "");
            plan.Patches.push_back({entry.GuestVa, newImport.GotAddress, std::move(bytes), description.str(), importIndex});
            continue;
        }
        // Guest import names carry a "#module#library" qualifier in .dynsym;
        // the NID itself is the part before the first '#'.
        const auto baseNid = [](const std::string& nid) { return nid.substr(0, nid.find('#')); };
        const std::string wantedBase = baseNid(wantedImport);
        const auto import = std::find_if(imports.begin(), imports.end(), [&](const ImportSlot& slot) { return baseNid(slot.Nid) == wantedBase; });
        if (import == imports.end()) {
            plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": import " + wantedImport + " not found");
            continue;
        }
        // A NID can own more than one GOT slot. Repurposing one while another
        // is still referenced would split callers between the old and the new
        // provider, so refuse unless every slot with this NID is unused.
        if (std::any_of(imports.begin(), imports.end(), [&](const ImportSlot& slot) { return baseNid(slot.Nid) == wantedBase && !slot.Unused; })) {
            plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": import " + wantedImport + " is still referenced; refusing to repurpose it");
            continue;
        }
        std::vector<std::uint8_t> bytes;
        try {
            bytes = EncodeGotJump(entry.GuestVa, import->GotAddress);
        } catch (const std::exception& error) {
            plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": " + error.what());
            continue;
        }
        const bool importOnly = ImportOnlyEnabled();
        if (importOnly) bytes.clear();
        const auto importIndex = static_cast<std::size_t>(import - imports.begin());
        if (!usedImports.insert(importIndex).second) {
            plan.Diagnostics.push_back(std::string("L4 ") + std::string(entry.Name) + ": import " + wantedImport + " is already used by another redirect");
            continue;
        }
        plan.Renames.push_back({importIndex, import->Nid, std::string(entry.NativeSymbol), nativeLibrary});
        std::ostringstream description;
        description << "L4 " << entry.Name << ": 0x" << std::hex << entry.GuestVa
                    << " -> GOT 0x" << import->GotAddress << " (" << entry.NativeSymbol << ")"
                    << (importOnly ? " [import-only: entry not patched]" : "");
        plan.Patches.push_back({entry.GuestVa, import->GotAddress, std::move(bytes), description.str(), importIndex});
    }
    // Planned counts. The pipeline adds only the patches it actually applied,
    // so a rename/patch refused for a segment or overlap reason is not counted.
    plan.Counts = {0, plan.Patches.size(), 0, plan.Patches.size()};
    return plan;
}

void AddStaticallyRedirectedCalls(const std::uint64_t count) {
    gStaticallyRedirectedCalls.fetch_add(count, std::memory_order_relaxed);
}

void AddGuestMemoryDependenciesRemoved(const std::uint64_t count) {
    gGuestMemoryDependenciesRemoved.fetch_add(count, std::memory_order_relaxed);
}

void NoteNativeEngineFunctionExecuted() {
    gNativeEngineFunctionsExecuted.fetch_add(1, std::memory_order_relaxed);
}

RedirectCounts SnapshotCounts() {
    return {
        gNativeEngineFunctionsExecuted.load(std::memory_order_relaxed),
        gStaticallyRedirectedCalls.load(std::memory_order_relaxed),
        gPm4PacketsEliminated.load(std::memory_order_relaxed),
        gGuestMemoryDependenciesRemoved.load(std::memory_order_relaxed),
    };
}

void ResetCounts() {
    gNativeEngineFunctionsExecuted.store(0, std::memory_order_relaxed);
    gStaticallyRedirectedCalls.store(0, std::memory_order_relaxed);
    gPm4PacketsEliminated.store(0, std::memory_order_relaxed);
    gGuestMemoryDependenciesRemoved.store(0, std::memory_order_relaxed);
}

std::string FormatCounts(const RedirectCounts& counts) {
    std::ostringstream text;
    text << "L4 counters: native_engine_functions_executed=" << counts.NativeEngineFunctionsExecuted
         << " statically_redirected_calls=" << counts.StaticallyRedirectedCalls
         << " pm4_packets_eliminated=" << counts.Pm4PacketsEliminated
         << " guest_memory_dependencies_removed=" << counts.GuestMemoryDependenciesRemoved;
    return text.str();
}

}
