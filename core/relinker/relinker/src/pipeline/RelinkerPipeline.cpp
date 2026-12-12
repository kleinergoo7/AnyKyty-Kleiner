#include <relinker/pipeline/RelinkerPipeline.hpp>
#include <l4/Redirect.hpp>
#include <nid/NidCompute.hpp>
#include <codegen/IInstructionScanner.hpp>
#include <elfpatcher/general/ElfConstants.hpp>
#include <relinker/analysis/UnusedNidFilter/PltCompactor.hpp>
#include <relinker/analysis/UnusedNidFilter/EhFrameReader.hpp>
#include <relinker/analysis/SceCodeExtent.hpp>
#include <relinker/analysis/RelativeJumpTables.hpp>
#include <relinker/analysis/ReplacedPltStubs.hpp>
#include <algorithm>
#include <iterator>
#include <sstream>

#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <utility>
#include <domain/ImportModule.hpp>
#include <relinker/parsing/RelrRelocations.hpp>

namespace Relinker {

using namespace Elfpatcher;

namespace {

constexpr std::uint16_t kEtNone = 0;
constexpr std::uint16_t kEtRel = 1;
constexpr std::uint16_t kEtCore = 4;
constexpr std::uint16_t kEtSceDynExec = 0xfe10;
constexpr std::uint16_t kEtSceDynamic = 0xfe18;

// L4-RUNTIME2: true when `boundary` is an instruction boundary in the entry
// bytes, i.e. the fallback trampoline can replay exactly that many bytes and
// continue at entry + boundary. The decoder is the relinker's own x86-64
// scanner, so no byte pattern is embedded.
bool EntryPrefixEndsAtInstructionBoundary(const std::vector<std::uint8_t>& entryBytes, const std::size_t boundary) {
    if (entryBytes.size() < boundary) return false;
    bool found = false;
    try {
        const auto limit = std::min<std::size_t>(entryBytes.size(), 16);
        const std::vector<std::uint8_t> code(entryBytes.begin(), entryBytes.begin() + static_cast<std::ptrdiff_t>(limit));
        const auto scanner = Codegen::MakeInstructionScanner();
        std::size_t offset = 0;
        scanner->VisitCodeSection(code, 0, limit, [&](const Codegen::InstructionMatch& match) {
            offset += match.Length;
            if (offset == boundary) found = true;
        });
    } catch (...) {
        // The short window can end in the middle of an instruction; the
        // boundaries visited before that point are still valid.
    }
    return found;
}

// L4-RUNTIME6: the PLT of the input image. The header is the canonical
// `ff 35 <GOT+8>` / `ff 25 <GOT+16>` pair; stub i is the next 16-byte entry and
// normally jumps through `GOT+24+8*i`. A stub that was replaced by a direct
// jump keeps its address but has no GOT target (0). Reading the real stubs is
// what lets the planner assert that no branch reaches the new GOT slot.
struct PltLayout {
    bool Found = false;
    VirtualAddress Header = 0;
    std::vector<VirtualAddress> StubAddresses;
    std::vector<VirtualAddress> StubGotTargets;
};

PltLayout ReadPltLayout(const std::vector<std::tuple<std::vector<std::uint8_t>, VirtualAddress, FileByteOffset>>& segments,
                        const std::uint64_t pltGot, const std::uint64_t relocationCount) {
    PltLayout layout;
    if (pltGot == 0 || relocationCount == 0) return layout;
    const auto readI32 = [](const std::vector<std::uint8_t>& bytes, const std::size_t at) {
        std::int32_t value = 0;
        std::memcpy(&value, bytes.data() + at, sizeof(value));
        return value;
    };
    const auto resolve = [](const VirtualAddress next, const std::int32_t displacement) {
        return next + static_cast<std::uint64_t>(static_cast<std::int64_t>(displacement));
    };
    for (const auto& [segment, segmentVAddr, segmentFileOffset] : segments) {
        static_cast<void>(segmentFileOffset);
        if (segment.size() < 16) continue;
        for (std::size_t at = 0; at + 16 <= segment.size(); ++at) {
            if (segment[at] != 0xff || segment[at + 1] != 0x35 || segment[at + 6] != 0xff || segment[at + 7] != 0x25) continue;
            if (resolve(segmentVAddr + at + 6, readI32(segment, at + 2)) != pltGot + 8) continue;
            if (resolve(segmentVAddr + at + 12, readI32(segment, at + 8)) != pltGot + 16) continue;
            if (relocationCount > (segment.size() - at - 16) / 16) return layout;
            layout.Found = true;
            layout.Header = segmentVAddr + at;
            for (std::uint64_t index = 0; index < relocationCount; ++index) {
                const std::size_t stub = at + 16 + static_cast<std::size_t>(index) * 16;
                layout.StubAddresses.push_back(segmentVAddr + stub);
                std::uint64_t target = 0;
                if (segment[stub] == 0xff && segment[stub + 1] == 0x25)
                    target = resolve(segmentVAddr + stub + 6, readI32(segment, stub + 2));
                layout.StubGotTargets.push_back(target);
            }
            return layout;
        }
    }
    return layout;
}

// L4-RUNTIME6: one qword of the loaded image. A VA in the zero-filled part of a
// PT_LOAD (p_memsz beyond p_filesz) reads as zero; an unmapped VA is nullopt.
std::optional<std::uint64_t> ReadImageQword(const std::vector<std::uint8_t>& raw, const std::vector<ProgramHeader>& headers, const std::uint64_t address) {
    for (const auto& header : headers) {
        if (header.Type != PT_LOAD || address < header.MappedAddress || address - header.MappedAddress >= header.MemorySize) continue;
        const auto offset = address - header.MappedAddress;
        if (offset + 8 > header.FileSize) return std::uint64_t{0};
        if (header.Offset + offset + 8 > raw.size()) return std::nullopt;
        std::uint64_t value = 0;
        std::memcpy(&value, raw.data() + header.Offset + offset, sizeof(value));
        return value;
    }
    return std::nullopt;
}

// L4-RUNTIME6: the first RIP-relative operand in executable code that resolves
// to `target`, or nullopt. This is the same "any opcode with a disp32 after a
// modrm RIP operand" shape the x86 decoder sees; scanning raw windows finds
// references the PLT map alone would miss (e.g. a pointer loaded into a
// register and called later).
std::optional<VirtualAddress> FindRipRelativeReference(
    const std::vector<std::tuple<std::vector<std::uint8_t>, VirtualAddress, FileByteOffset>>& segments,
    const std::uint64_t target) {
    for (const auto& [segment, segmentVAddr, segmentFileOffset] : segments) {
        static_cast<void>(segmentFileOffset);
        for (std::size_t at = 0; at + 4 <= segment.size(); ++at) {
            std::int32_t displacement = 0;
            std::memcpy(&displacement, segment.data() + at, sizeof(displacement));
            if (segmentVAddr + at + 4 + static_cast<std::uint64_t>(static_cast<std::int64_t>(displacement)) == target)
                return segmentVAddr + at;
        }
    }
    return std::nullopt;
}

}

RelinkerPipeline::RelinkerPipeline(std::shared_ptr<IElfReader> elfReader, std::shared_ptr<ISyscallScanner> syscallScanner, std::shared_ptr<ICallSiteResolver> callSiteResolver, std::shared_ptr<IValidationPolicy> validationPolicy, std::shared_ptr<ISysVDynamicSectionBuilder> dynamicSectionBuilder, std::shared_ptr<IUnusedNidFilter> unusedNidFilter, std::uint32_t unusedFilterLevel, Domain::IProgress& progress, const bool functionSymbolRoots)
    : elfReader(std::move(elfReader))
    , syscallScanner(std::move(syscallScanner))
    , callSiteResolver(std::move(callSiteResolver))
    , validationPolicy(std::move(validationPolicy))
    , dynamicSectionBuilder(std::move(dynamicSectionBuilder))
    , unusedNidFilter(std::move(unusedNidFilter))
    , unusedFilterLevel(unusedFilterLevel)
    , progress(progress)
    , functionSymbolRoots(functionSymbolRoots)
{
    if (!this->elfReader || !this->syscallScanner || !this->callSiteResolver || !this->validationPolicy || !this->dynamicSectionBuilder || !this->unusedNidFilter) throw RelinkerException("Missing relinker pipeline dependency");
    if (unusedFilterLevel > 2) throw RelinkerException("Unused NID filter level must be 0, 1 or 2");
}

std::string RelinkerPipeline::relocationTypeName(std::uint32_t type) {
    switch (type) {
        case 1: return "R_X86_64_64";
        case 2: return "R_X86_64_PC32";
        case 6: return "R_X86_64_GLOB_DAT";
        case 7: return "R_X86_64_JUMP_SLOT";
        case 10: return "R_X86_64_32";
        case 16: return "R_X86_64_DTPMOD64";
        case 17: return "R_X86_64_DTPOFF64";
        case 18: return "R_X86_64_TPOFF64";
        default: {
            std::ostringstream oss;
            oss << "UNKNOWN(" << type << ")";
            return oss.str();
        }
    }
}

RelinkResult RelinkerPipeline::Relink() {
    const auto inputType = elfReader->ReadHeader().Type;
    if (inputType == kEtRel)
        throw RelinkerException("ET_REL relocatable inputs are not supported");
    if (inputType == kEtNone)
        throw RelinkerException("ET_NONE inputs do not specify an ELF object type");
    if (inputType == kEtCore)
        throw RelinkerException("ET_CORE core dumps are not executable images");
    if (inputType == ET_EXEC)
        throw RelinkerException("ET_EXEC inputs are linked at fixed addresses; conversion requires a position-independent image", 0x10);
    if (inputType != ET_DYN && inputType != kEtSceDynExec && inputType != kEtSceDynamic) {
        std::ostringstream message;
        message << "Unsupported ELF object type 0x" << std::hex << inputType << ": expected ET_DYN, 0xfe10 or 0xfe18";
        throw RelinkerException(message.str(), 0x10);
    }

    auto programHeaders = elfReader->ReadProgramHeaders();

    std::vector<std::uint8_t> textSection;
    VirtualAddress textVAddr = 0;
    std::vector<std::tuple<std::vector<std::uint8_t>, VirtualAddress, FileByteOffset>> executableSegments;
    VirtualAddress gotVAddr = 0;
    ByteCount gotSize = 0;

    for (const auto& ph : programHeaders) {
        if (ph.Type == PT_LOAD && (ph.Flags & ~7u) != 0)
            throw RelinkerException("Unsupported PT_LOAD permission flags", ph.Offset);
        if (ph.Type == PT_LOAD && (ph.Flags & PF_X) != 0) {
            auto segment = elfReader->ReadSegment(ph);
            if (!segment.empty()) {
                if (executableSegments.empty()) {
                    if (unusedFilterLevel != 0) textSection = segment;
                    textVAddr = ph.MappedAddress;
                }
                executableSegments.emplace_back(std::move(segment), ph.MappedAddress, ph.Offset);
            }
        }
    }

    FileByteOffset sceTableBase = 0;
    ByteCount sceTableSize = 0;
    bool hasSceDynlibData = false;
    for (const auto& ph : programHeaders) {
        if (ph.Type != PT_SCE_DYNLIBDATA)
            continue;
        if (hasSceDynlibData)
            throw RelinkerException("Multiple PT_SCE_DYNLIBDATA segments", ph.Offset);
        hasSceDynlibData = true;
        sceTableBase = ph.Offset;
        sceTableSize = ph.FileSize;
    }

    std::vector<DynamicTag> dynTags;
    bool hasDynamicSegment = false;

    for (const auto& ph : programHeaders) {
        if (ph.Type != PT_DYNAMIC)
            continue;
        if (hasDynamicSegment)
            throw RelinkerException("Multiple PT_DYNAMIC segments", ph.Offset);

        hasDynamicSegment = true;
        dynTags = elfReader->ReadDynamicTags(ph);
    }

    if (!hasDynamicSegment)
        throw RelinkerException("No PT_DYNAMIC segment found");

    const std::vector<std::uint8_t>& raw = elfReader->GetRawBytes();

    bool hasEhFrameSegment = false;
    for (const auto& ph : programHeaders) {
        if (ph.Type != PT_GNU_EH_FRAME)
            continue;
        if (hasEhFrameSegment)
            throw RelinkerException("Multiple PT_GNU_EH_FRAME segments", ph.Offset);
        hasEhFrameSegment = true;
    }

    auto hasTag = [&](const std::int64_t tag) {
        for (const auto& t : dynTags)
            if (t.Tag == tag)
                return true;
        return false;
    };

    auto getTagValue = [&](const std::int64_t tag) -> std::uint64_t {
        const char* name = "unknown";
        switch (tag) {
        case DT_OS_STRTAB: name = "DT_OS_STRTAB"; break;
        case DT_STRTAB: name = "DT_STRTAB"; break;
        case DT_OS_STRSZ: name = "DT_OS_STRSZ"; break;
        case DT_STRSZ: name = "DT_STRSZ"; break;
        case DT_OS_SYMTAB: name = "DT_OS_SYMTAB"; break;
        case DT_SYMTAB: name = "DT_SYMTAB"; break;
        case DT_OS_SYMENT: name = "DT_OS_SYMENT"; break;
        case DT_SYMENT: name = "DT_SYMENT"; break;
        case DT_OS_PLTGOT: name = "DT_OS_PLTGOT"; break;
        case DT_PLTGOT: name = "DT_PLTGOT"; break;
        case DT_OS_PLTREL: name = "DT_OS_PLTREL"; break;
        case DT_PLTREL: name = "DT_PLTREL"; break;
        case DT_OS_PLTRELSZ: name = "DT_OS_PLTRELSZ"; break;
        case DT_PLTRELSZ: name = "DT_PLTRELSZ"; break;
        case DT_OS_JMPREL: name = "DT_OS_JMPREL"; break;
        case DT_JMPREL: name = "DT_JMPREL"; break;
        case DT_OS_RELA: name = "DT_OS_RELA"; break;
        case DT_RELA: name = "DT_RELA"; break;
        case DT_OS_RELASZ: name = "DT_OS_RELASZ"; break;
        case DT_RELASZ: name = "DT_RELASZ"; break;
        case DT_OS_RELAENT: name = "DT_OS_RELAENT"; break;
        case DT_RELAENT: name = "DT_RELAENT"; break;
        case DT_OS_SYMTABSZ: name = "DT_OS_SYMTABSZ"; break;
        }
        std::optional<std::uint64_t> value;
        for (const auto& t : dynTags) {
            if (t.Tag != tag)
                continue;
            if (value && *value != t.Value)
                throw RelinkerException(std::string("Conflicting duplicate ") + name + " tags");
            value = t.Value;
        }
        if (value)
            return *value;
        std::ostringstream message;
        message << "Required dynamic tag " << name << " (0x" << std::hex << tag << ") not found";
        throw RelinkerException(message.str());
    };

    auto requireExactlyOneOf = [&](const std::int64_t osTag, const std::int64_t sysvTag, const char* name) {
        const bool hasOs = hasTag(osTag);
        const bool hasSysv = hasTag(sysvTag);
        if (hasOs && hasSysv)
            throw RelinkerException(std::string("Both DT_OS_ and DT_ variants present for ") + name);
        if (!hasOs && !hasSysv) {
            std::ostringstream message;
            message << "Neither DT_OS_ nor DT_ variant present for " << name << " (tags 0x" << std::hex << osTag << " and 0x" << sysvTag << ")";
            throw RelinkerException(message.str());
        }
        return hasOs;
    };

    auto readAsOffset = [&](const std::int64_t osTag, const std::int64_t sysvTag, const char* name) -> FileByteOffset {
        if (requireExactlyOneOf(osTag, sysvTag, name)) {
            const std::uint64_t value = getTagValue(osTag);
            if (value > std::numeric_limits<FileByteOffset>::max() - sceTableBase)
                throw RelinkerException(std::string("Adding PT_SCE_DYNLIBDATA base to ") + name + " overflows", value);
            return sceTableBase + value;
        }
        return elfReader->TranslateVirtualAddress(getTagValue(sysvTag));
    };

    auto readAsSize = [&](const std::int64_t osTag, const std::int64_t sysvTag, const char* name) -> ByteCount {
        requireExactlyOneOf(osTag, sysvTag, name);
        return hasTag(osTag) ? getTagValue(osTag) : getTagValue(sysvTag);
    };

    auto validateSceTableRange = [&](const std::int64_t osTag, const FileByteOffset offset, const ByteCount size, const char* name) {
        if (!hasSceDynlibData || !hasTag(osTag)) return;
        if (size == 0 || offset > raw.size() || size > raw.size() - offset) return;
        if (offset < sceTableBase || offset - sceTableBase > sceTableSize || size > sceTableSize - (offset - sceTableBase))
            throw RelinkerException(std::string(name) + " is outside PT_SCE_DYNLIBDATA", offset);
    };

    const bool hasPltRelocations = hasTag(DT_OS_PLTRELSZ) || hasTag(DT_PLTRELSZ)
        || hasTag(DT_OS_PLTREL) || hasTag(DT_PLTREL)
        || hasTag(DT_OS_JMPREL) || hasTag(DT_JMPREL);
    if (hasPltRelocations || hasTag(DT_OS_PLTGOT) || hasTag(DT_PLTGOT)) {
        gotVAddr = requireExactlyOneOf(DT_OS_PLTGOT, DT_PLTGOT, "DT_PLTGOT")
            ? getTagValue(DT_OS_PLTGOT)
            : getTagValue(DT_PLTGOT);
    }

    const FileByteOffset dynStrTabOffset = readAsOffset(DT_OS_STRTAB, DT_STRTAB, "DT_STRTAB");
    const ByteCount dynStrTabSize = readAsSize(DT_OS_STRSZ, DT_STRSZ, "DT_STRSZ");
    validateSceTableRange(DT_OS_STRTAB, dynStrTabOffset, dynStrTabSize, "Dynamic string table");

    const FileByteOffset dynSymTabOffset = readAsOffset(DT_OS_SYMTAB, DT_SYMTAB, "DT_SYMTAB");
    constexpr std::size_t symEntSize = 24;
    const auto symbolEntrySize = readAsSize(DT_OS_SYMENT, DT_SYMENT, "DT_SYMENT");
    if (symbolEntrySize != symEntSize)
        throw RelinkerException("Unsupported DT_SYMENT value: " + std::to_string(symbolEntrySize) + "; expected 24 bytes");

    FileByteOffset dynJmpRelOffset = 0;
    if (hasPltRelocations) {
        gotSize = readAsSize(DT_OS_PLTRELSZ, DT_PLTRELSZ, "DT_PLTRELSZ");
        const std::int64_t jmprelType = requireExactlyOneOf(DT_OS_PLTREL, DT_PLTREL, "DT_PLTREL")
            ? getTagValue(DT_OS_PLTREL)
            : getTagValue(DT_PLTREL);
        if (jmprelType != DT_RELA)
            throw RelinkerException("Unsupported DT_PLTREL type: " + std::to_string(jmprelType) + "; expected DT_RELA (7)");
        dynJmpRelOffset = readAsOffset(DT_OS_JMPREL, DT_JMPREL, "DT_JMPREL");
        if (gotSize % 24 != 0)
            throw RelinkerException("Invalid DT_PLTRELSZ value: " + std::to_string(gotSize) + " bytes; expected a multiple of 24 bytes");
        validateSceTableRange(DT_OS_JMPREL, dynJmpRelOffset, gotSize, "Jump relocation table");
    }
    const ByteCount dynJmpRelSize = gotSize;

    if (hasTag(DT_REL) || hasTag(DT_RELSZ) || hasTag(DT_RELENT))
        throw RelinkerException("DT_REL relocations are not supported");

    const bool hasRelaTable = hasTag(DT_OS_RELA) || hasTag(DT_RELA)
        || hasTag(DT_OS_RELASZ) || hasTag(DT_RELASZ);
    FileByteOffset dynRelaOffset = 0;
    ByteCount dynRelaSize = 0;
    if (hasRelaTable) {
        dynRelaOffset = readAsOffset(DT_OS_RELA, DT_RELA, "DT_RELA");
        dynRelaSize = readAsSize(DT_OS_RELASZ, DT_RELASZ, "DT_RELASZ");
        validateSceTableRange(DT_OS_RELA, dynRelaOffset, dynRelaSize, "Relocation table");
    }
    constexpr std::size_t relaEntSize = 24;
    if (hasRelaTable || hasTag(DT_OS_RELAENT) || hasTag(DT_RELAENT)) {
        const auto relocationEntrySize = readAsSize(DT_OS_RELAENT, DT_RELAENT, "DT_RELAENT");
        if (relocationEntrySize != relaEntSize)
            throw RelinkerException("Unsupported DT_RELAENT value: " + std::to_string(relocationEntrySize) + "; expected 24 bytes");
    }
    if (dynRelaSize % relaEntSize != 0)
        throw RelinkerException("Invalid DT_RELASZ value: " + std::to_string(dynRelaSize) + " bytes; expected a multiple of 24 bytes");

    std::vector<std::pair<std::uint64_t, std::string>> neededLibraryNamesByStrOffset;
    for (const auto& tag : dynTags)
        if (tag.Tag == DT_NEEDED)
            neededLibraryNamesByStrOffset.emplace_back(tag.Value, std::string());

    std::vector<NidReference> nidRefs;
    std::vector<std::string> neededLibraries;

    const auto relrRelocations = ReadRelrRelocations(raw, programHeaders, dynTags);
    const std::optional<ByteCount> dynSymTabSize = hasTag(DT_OS_SYMTABSZ)
        ? std::optional<ByteCount>(getTagValue(DT_OS_SYMTABSZ)) : std::nullopt;
    std::optional<ByteCount> dynSymTabBound = dynSymTabSize;
    if (hasSceDynlibData && hasTag(DT_OS_SYMTAB)) {
        if (dynSymTabOffset < sceTableBase || dynSymTabOffset - sceTableBase > sceTableSize)
            throw RelinkerException("Dynamic symbol table is outside PT_SCE_DYNLIBDATA", dynSymTabOffset);
        const ByteCount sceSymTabSize = sceTableSize - (dynSymTabOffset - sceTableBase);
        if (!dynSymTabBound || sceSymTabSize < *dynSymTabBound)
            dynSymTabBound = sceSymTabSize;
    }
    validateSceTableRange(DT_OS_SYMTAB, dynSymTabOffset, dynSymTabSize.value_or(0), "Dynamic symbol table");

    if (dynStrTabOffset > raw.size() || dynStrTabSize > raw.size() - dynStrTabOffset)
        throw RelinkerException("Dynamic string table is out of bounds", dynStrTabOffset);

    if (hasPltRelocations && (dynJmpRelOffset > raw.size() || dynJmpRelSize > raw.size() - dynJmpRelOffset))
        throw RelinkerException("Jump relocation table is out of bounds", dynJmpRelOffset);

    if (dynRelaOffset > raw.size() || dynRelaSize > raw.size() - dynRelaOffset)
        throw RelinkerException("Relocation table is out of bounds", dynRelaOffset);

    if (dynRelaSize != 0 && dynJmpRelSize != 0
        && dynRelaOffset < dynJmpRelOffset + dynJmpRelSize && dynJmpRelOffset < dynRelaOffset + dynRelaSize
        && dynRelaOffset % relaEntSize != dynJmpRelOffset % relaEntSize)
        throw RelinkerException("Unaligned overlapping relocation tables", dynJmpRelOffset);

    auto readCStr = [&](FileByteOffset strOff) -> std::string {
        if (strOff >= dynStrTabSize)
            throw RelinkerException("Dynamic string offset is outside DT_STRSZ", strOff);
        if (strOff == 0 && raw[dynStrTabOffset] != 0)
            throw RelinkerException("Dynamic string table does not begin with a NUL byte", dynStrTabOffset);
        std::string result;
        FileByteOffset pos = dynStrTabOffset + strOff;
        const FileByteOffset end = dynStrTabOffset + dynStrTabSize;
        while (pos < end && raw[pos] != 0)
            result.push_back(static_cast<char>(raw[pos++]));
        if (pos == end)
            throw RelinkerException("Dynamic string is not NUL-terminated within DT_STRSZ", strOff);
        return result;
    };

    for (auto& [fst, snd] : neededLibraryNamesByStrOffset) {
        snd = readCStr(fst);
        if (snd.empty() || snd.find_first_of("\\:$\r\n") != std::string::npos)
            throw RelinkerException("Invalid dependency: " + snd, dynStrTabOffset + fst);
        neededLibraries.push_back(snd);
    }

    std::vector<std::uint64_t> moduleImports;
    std::vector<std::uint64_t> ps4ModuleImports;
    std::set<std::uint64_t> ownModules;
    for (const auto& tag : dynTags) {
        if (tag.Tag == 0x61000043 || tag.Tag == 0x6100000d) ownModules.insert(tag.Value >> 48);
        else if (tag.Tag == 0x61000045) moduleImports.push_back(tag.Value);
        else if (tag.Tag == 0x6100000f) ps4ModuleImports.push_back(tag.Value);
    }
    if (!moduleImports.empty() && !ps4ModuleImports.empty())
        throw RelinkerException("Executable mixes PS4 and PS5 needed-module tags");
    std::map<std::uint64_t, std::string> importModules;
    for (const auto value : moduleImports.empty() ? ps4ModuleImports : moduleImports)
        if (!importModules.emplace(value >> 48, readCStr(value & 0xffffffffu)).second)
            throw RelinkerException("Duplicate import module ID");

    auto relaEntryPos = [&](const FileByteOffset relaOff, const ByteCount off) -> FileByteOffset {
        if (relaOff > raw.size() || off > raw.size() - relaOff || relaEntSize > raw.size() - relaOff - off)
            throw RelinkerException("Relocation entry out of bounds", relaOff);
        return relaOff + off;
    };

    auto symbolEntryPos = [&](const std::uint32_t symIdx) -> FileByteOffset {
        const ByteCount off = static_cast<ByteCount>(symIdx) * symEntSize;
        const FileByteOffset symOff = dynSymTabOffset + off;
        if (symOff < dynSymTabOffset || symOff > raw.size() || raw.size() - symOff < symEntSize
            || (dynSymTabBound && (off > *dynSymTabBound || symEntSize > *dynSymTabBound - off)))
            throw RelinkerException("Symbol table entry out of bounds", symOff);
        if (symIdx == 0 && std::any_of(raw.begin() + static_cast<std::ptrdiff_t>(symOff), raw.begin() + static_cast<std::ptrdiff_t>(symOff + symEntSize),
                                       [](const std::uint8_t byte) { return byte != 0; }))
            throw RelinkerException("Dynamic symbol table entry 0 is not a null symbol entry", symOff);
        return symOff;
    };

    auto isZeroSectionSymbol = [&](const std::uint32_t symIdx) {
        const FileByteOffset symOff = symbolEntryPos(symIdx);
        std::uint64_t value = 0;
        std::memcpy(&value, raw.data() + symOff + 8, sizeof(value));
        return (raw[symOff + 4] & 0xf) == 3 && value == 0;
    };

    const auto isTlsRelocation = [](const std::uint32_t type) {
        return type == R_X86_64_DTPMOD64 || type == R_X86_64_DTPOFF64 || type == R_X86_64_TPOFF64;
    };

    const auto tlsSegment = std::find_if(programHeaders.begin(), programHeaders.end(),
                                         [](const ProgramHeader& ph) { return ph.Type == PT_TLS && ph.MemorySize != 0; });
    const bool hasNonEmptyTlsSegment = tlsSegment != programHeaders.end();

    const auto definedTlsSymbolValue = [&](const std::uint32_t symIdx, const FileByteOffset pos) -> std::optional<std::uint64_t> {
        const FileByteOffset symOff = symbolEntryPos(symIdx);
        std::uint16_t section = 0;
        std::memcpy(&section, raw.data() + symOff + 6, sizeof(section));
        const auto type = raw[symOff + 4] & 15;
        if (section == SHN_UNDEF && type != STT_TLS)
            throw RelinkerException("TLS relocation names an undefined symbol that is not STT_TLS", pos);
        if (section == SHN_UNDEF)
            return std::nullopt;
        if (type != STT_TLS)
            throw RelinkerException("TLS relocation names a defined symbol that is not STT_TLS", pos);
        if (section >= SHN_LORESERVE)
            throw RelinkerException("Unsupported executable TLS symbol section", pos);
        std::uint64_t value = 0;
        std::memcpy(&value, raw.data() + symOff + 8, sizeof(value));
        std::uint64_t size = 0;
        std::memcpy(&size, raw.data() + symOff + 16, sizeof(size));
        if (hasNonEmptyTlsSegment && (value > tlsSegment->MemorySize || size > tlsSegment->MemorySize - value))
            throw RelinkerException("TLS symbol exceeds TLS segment", pos);
        return value;
    };
    const auto definedTlsSymbol = [&](const std::uint32_t symIdx, const FileByteOffset pos) {
        return definedTlsSymbolValue(symIdx, pos).has_value();
    };

    auto extractRela = [&](const FileByteOffset relaOff, const ByteCount relaSize, const bool plt) {
        for (ByteCount off = 0; relaSize >= relaEntSize && off <= relaSize - relaEntSize; off += relaEntSize) {
            const FileByteOffset pos = relaEntryPos(relaOff, off);
            if (!plt && pos >= dynJmpRelOffset && pos - dynJmpRelOffset < dynJmpRelSize)
                continue;

            std::uint64_t rOffset = 0, rInfo = 0;
            std::int64_t rAddend = 0;
            std::memcpy(&rOffset, raw.data() + pos, 8);
            std::memcpy(&rInfo, raw.data() + pos + 8, 8);
            std::memcpy(&rAddend, raw.data() + pos + 16, 8);

            const std::uint32_t symIdx = static_cast<std::uint32_t>(rInfo >> 32);
            const std::uint32_t relType = static_cast<std::uint32_t>(rInfo & 0xffffffff);

            if (relType != R_X86_64_NONE && !relrRelocations.empty()) {
                const auto nextRelr = relrRelocations.lower_bound(rOffset);
                if ((nextRelr != relrRelocations.end() && nextRelr->first - rOffset < 8)
                    || (nextRelr != relrRelocations.begin() && rOffset - std::prev(nextRelr)->first < 8))
                    throw RelinkerException("RELR target overlaps RELA relocation", rOffset);
            }

            validationPolicy->ValidateRelocationTypeSupported(relType, pos);

            if (plt && relType != R_X86_64_JUMP_SLOT)
                throw RelinkerException("Unsupported PLT relocation type", pos);

            if (relType == R_X86_64_NONE)
                continue;

            if (relType == 8) {
                if (symIdx != 0 && !isZeroSectionSymbol(symIdx))
                    throw RelinkerException("RELATIVE relocation has a nonzero symbol index", pos);
                continue;
            }

            if (isTlsRelocation(relType) && (symIdx == 0 || definedTlsSymbol(symIdx, pos)))
                continue;

            const FileByteOffset symOff = symbolEntryPos(symIdx);
            if (!isTlsRelocation(relType) && (raw[symOff + 4] & 15) == STT_TLS)
                throw RelinkerException("Non-TLS relocation names an STT_TLS symbol", pos);

            std::uint32_t nameOff = 0;
            std::memcpy(&nameOff, raw.data() + symOff, 4);

            const auto name = readCStr(nameOff);
            std::uint16_t section = 0;
            std::memcpy(&section, raw.data() + symOff + 6, sizeof(section));
            if (section == SHN_UNDEF && (raw[symOff + 4] >> 4) == STB_LOCAL && (raw[symOff + 5] & 3) != 0)
                throw RelinkerException("Undefined local symbol has non-default visibility: " + name, symOff);
            if (name.empty() && (raw.size() - symOff < symEntSize
                                 || std::any_of(raw.begin() + static_cast<std::ptrdiff_t>(symOff), raw.begin() + static_cast<std::ptrdiff_t>(symOff + symEntSize),
                                                [](const std::uint8_t byte) { return byte != 0; })))
                throw RelinkerException("Unnamed import symbol is not a null symbol entry", symOff);
            if (section != SHN_UNDEF && ((raw[symOff + 4] >> 4) < STB_GLOBAL || (raw[symOff + 5] & 3) == 1 || (raw[symOff + 5] & 3) == 2))
                throw RelinkerException("Relocation names a defined symbol that is local, hidden or internal: " + name, symOff);
            const bool weak = (raw[symOff + 4] >> 4) == STB_WEAK;
            const auto symbolType = static_cast<std::uint8_t>(raw[symOff + 4] & 15);
            const bool function = symbolType == STT_FUNC;
            nidRefs.push_back({name, Domain::ImportModule(name, importModules, neededLibraries, ownModules), relType, pos, rOffset, rAddend, weak, function, symbolType});
        }
    };

    extractRela(dynRelaOffset, dynRelaSize, false);
    extractRela(dynJmpRelOffset, dynJmpRelSize, true);

    std::vector<std::pair<VirtualAddress, VirtualAddress>> unwindRanges;
    std::vector<std::vector<CodeRange>> segmentUnwindRanges(executableSegments.size());
    const bool sceImage = std::any_of(programHeaders.begin(), programHeaders.end(), [](const ProgramHeader& ph) { return ph.Type == PT_SCE_DYNLIBDATA; });
    const bool hasEhFrame = sceImage || std::any_of(programHeaders.begin(), programHeaders.end(), [](const ProgramHeader& ph) { return ph.Type == PT_GNU_EH_FRAME; });
    std::vector<UnusedNidFilter::StrictCodeRegion> unwindFunctions;
    if (hasEhFrame) {
        unwindFunctions = UnusedNidFilter::ReadExceptionFunctions(raw, programHeaders, {}, {});
        for (const auto& function : unwindFunctions) unwindRanges.emplace_back(function.Begin, function.End);
        std::sort(unwindRanges.begin(), unwindRanges.end());
        if (sceImage)
            for (std::size_t index = 0; index < executableSegments.size(); ++index) {
                auto& [segment, segmentVAddr, segmentFileOffset] = executableSegments[index];
                static_cast<void>(segmentFileOffset);
                if (const auto codeEnd = FindSceCodeEnd(segment, segmentVAddr, unwindFunctions, gotVAddr, dynJmpRelSize))
                    segment.resize(*codeEnd - segmentVAddr);
                segmentUnwindRanges[index] = SceUnwindRanges(segment, segmentVAddr, unwindFunctions);
            }
    }

    std::vector<std::vector<ReplacedPltStub>> replacedStubs;
    for (const auto& [segment, segmentVAddr, segmentFileOffset] : executableSegments) {
        static_cast<void>(segmentFileOffset);
        for (const auto& stub : replacedStubs.emplace_back(FindReplacedPltStubs(segment, segmentVAddr, gotVAddr, dynJmpRelSize))) {
            const auto import = std::find_if(nidRefs.begin(), nidRefs.end(), [&](const NidReference& reference) { return reference.RelocationTypeValue == R_X86_64_JUMP_SLOT && reference.RelocationAddress == stub.GotEntry; });
            const std::string_view name = import == nidRefs.end() ? std::string_view{} : std::string_view{import->Nid};
            progress.Message(DescribeReplacedPltStub(stub, {}, name.substr(0, name.find('#'))));
        }
    }

    std::vector<std::vector<std::uint8_t>> scanSegments;
    for (const auto& [segment, segmentVAddr, segmentFileOffset] : executableSegments) {
        static_cast<void>(segmentFileOffset);
        auto& scanSegment = scanSegments.emplace_back(segment);
        for (const auto& table : FindRelativeJumpTables(segment, segmentVAddr, unwindRanges))
            std::fill(scanSegment.begin() + static_cast<std::ptrdiff_t>(table.Begin - segmentVAddr), scanSegment.begin() + static_cast<std::ptrdiff_t>(table.End - segmentVAddr), std::uint8_t{0x90});
    }

    std::vector<RelinkPatch> syscallPatches;
    for (std::size_t index = 0; index < executableSegments.size(); ++index) {
        auto& [segment, segmentVAddr, segmentFileOffset] = executableSegments[index];
        auto& scanSegment = scanSegments[index];
        std::vector<std::size_t> syscallTraps;
        try {
            syscallTraps = syscallScanner->ScanCodeSectionForSyscalls(scanSegment, segmentVAddr, scanSegment.size(), {}, segmentUnwindRanges[index]);
        } catch (const RelinkerException& error) {
            const auto cause = DescribeReplacedPltStubReaching(replacedStubs[index], segment, segmentVAddr, error.FailureOffset);
            if (cause.empty()) throw;
            RelinkerException explained(error.what() + cause, error.FailureOffset);
            explained.InputPath = error.InputPath;
            throw explained;
        }
        for (const auto offset : syscallTraps) {
            if (offset > segment.size() || segment.size() - offset < 2u)
                throw RelinkerException("Syscall trap patch exceeds executable segment", segmentVAddr + offset);
            segment[offset] = scanSegment[offset] = 0x0F;
            segment[offset + 1] = scanSegment[offset + 1] = 0x0B;
            syscallPatches.push_back({segmentFileOffset + offset, {0x0F, 0x0B}});
        }
    }


    std::vector<std::pair<ByteCount, std::string>> exportedSymbols;
    std::vector<VirtualAddress> exportedFunctions;
    std::map<VirtualAddress, std::uint64_t> exportedFunctionSizes;
    if (hasTag(DT_OS_SYMTABSZ)) {
        const auto symbolBytes = getTagValue(DT_OS_SYMTABSZ);
        if (symbolBytes % symEntSize != 0 || dynSymTabOffset > raw.size() || symbolBytes > raw.size() - dynSymTabOffset)
            throw RelinkerException("Invalid executable dynamic symbol table size");
        std::map<std::string, const std::uint8_t*> exportEntries;
        for (ByteCount off = symEntSize; off < symbolBytes; off += symEntSize) {
            const auto* symbol = raw.data() + dynSymTabOffset + off;
            std::uint16_t section = 0;
            std::memcpy(&section, symbol + 6, sizeof(section));
            if (section == 0 || (symbol[4] >> 4) == 0 || (symbol[5] & 3) == 1 || (symbol[5] & 3) == 2) continue;
            std::uint32_t sourceName = 0;
            std::memcpy(&sourceName, symbol, sizeof(sourceName));
            auto name = readCStr(sourceName);
            name.resize(name.find('#') == std::string::npos ? name.size() : name.find('#'));
            const FileByteOffset entryOffset = dynSymTabOffset + off;
            const auto type = symbol[4] & 15;
            if (name.empty())
                throw RelinkerException("Empty executable export name", entryOffset);
            if ((symbol[4] >> 4) > STB_WEAK || (symbol[5] & ~3) != 0 || (type != STT_NOTYPE && type != STT_OBJECT && type != STT_FUNC && type != STT_TLS))
                throw RelinkerException("Unsupported executable export attributes: " + name, entryOffset);
            if (const auto [previous, inserted] = exportEntries.emplace(name, symbol); !inserted && std::memcmp(previous->second + 4, symbol + 4, symEntSize - 4) != 0)
                throw RelinkerException("Conflicting executable exports after stripping #: " + name, entryOffset);
            std::uint64_t value = 0;
            std::uint64_t size = 0;
            std::memcpy(&value, symbol + 8, sizeof(value));
            std::memcpy(&size, symbol + 16, sizeof(size));
            if (type == STT_TLS) {
                if (section >= SHN_LORESERVE)
                    throw RelinkerException("Unsupported executable TLS export section: " + name, entryOffset);
                const auto tls = std::find_if(programHeaders.begin(), programHeaders.end(),
                                              [](const ProgramHeader& ph) { return ph.Type == PT_TLS; });
                if (tls == programHeaders.end())
                    throw RelinkerException("Executable TLS export has no PT_TLS segment: " + name, entryOffset);
                if (value > tls->MemorySize || size > tls->MemorySize - value)
                    throw RelinkerException("Executable TLS export exceeds PT_TLS: " + name, entryOffset);
            } else if (section != SHN_ABS) {
                if (section >= SHN_LORESERVE)
                    throw RelinkerException("Unsupported executable export section: " + name, entryOffset);
                const std::uint32_t flags = type == STT_FUNC ? PF_X : 0;
                const bool functionRoot = functionSymbolRoots && type == STT_FUNC;
                const auto extent = functionRoot ? 1 : std::max<std::uint64_t>(size, 1);
                const bool mapped = std::any_of(programHeaders.begin(), programHeaders.end(), [&](const ProgramHeader& ph) {
                    return ph.Type == PT_LOAD && (ph.Flags & flags) == flags && value >= ph.MappedAddress &&
                           value - ph.MappedAddress < (functionRoot ? ph.FileSize : ph.MemorySize) && extent <= (functionRoot ? ph.FileSize : ph.MemorySize) - (value - ph.MappedAddress);
                });
                if (!mapped) {
                    std::ostringstream message;
                    message << "Executable export " << name << " at 0x" << std::hex << value
                            << (size > 1 ? " (" + std::to_string(size) + " bytes) does not fit inside " : " is not inside ")
                            << (flags != 0 ? "an executable" : "a") << " PT_LOAD segment";
                    throw RelinkerException(message.str(), entryOffset);
                }
            }
            exportedSymbols.emplace_back(off, std::move(name));
            const auto binding = symbol[4] >> 4;
            if ((binding == STB_GLOBAL || binding == STB_WEAK) && type == STT_FUNC && section != SHN_ABS) {
                exportedFunctions.push_back(value);
                if (size != 0) exportedFunctionSizes[value] = size;
            }
        }
    }
    for (const auto& function : unwindFunctions) {
        for (const auto target : function.ExtraTargets) exportedFunctions.push_back(target);
    }

    progress.Report({Domain::ProgressStage::Imports, {}, 0, 1});
    const std::size_t originalNidCount = nidRefs.size();
    const auto originalNidRefs = nidRefs;
    { std::ostringstream message; message << "NID input: " << originalNidCount << " references\n"; progress.Message(message.str()); }

    if (unusedFilterLevel == 2) {
        if (executableSegments.size() > 1)
            throw RelinkerException("Strict NID filtering does not support multiple executable segments");
        nidRefs = unusedNidFilter->Filter(nidRefs, raw, textSection, textVAddr);
        if (nidRefs.size() > originalNidCount) throw RelinkerException("Strict NID filter increased the reference count");
        { std::ostringstream message; message << "Strict filtering total: " << originalNidCount << " -> " << nidRefs.size() << "; filtered=" << originalNidCount - nidRefs.size() << "\n"; progress.Message(message.str()); }
    } else if (unusedFilterLevel == 1) {
        std::vector<NidReference> pltRefs;
        std::vector<NidReference> nonPltRefs;
        for (const auto& ref : nidRefs) {
            if (ref.RelocationTypeValue == R_X86_64_JUMP_SLOT)
                pltRefs.push_back(ref);
            else
                nonPltRefs.push_back(ref);
        }

        { std::ostringstream message; message << "PLT preservation: " << pltRefs.size() << " -> " << pltRefs.size() << "; filtered=0\n"; progress.Message(message.str()); }
        const std::size_t nonPltCount = nonPltRefs.size();
        if (executableSegments.size() > 1) {
            { std::ostringstream message; message << "CFG/GOT filtering skipped: multiple executable segments are not modeled; "
                      << nonPltCount << " -> " << nonPltCount << "; filtered=0\n"; progress.Message(message.str()); }
        } else {
            nonPltRefs = unusedNidFilter->Filter(nonPltRefs, raw, textSection, textVAddr, exportedFunctions);
            if (nonPltRefs.size() > nonPltCount) throw RelinkerException("Unused NID filter increased the reference count");
            { std::ostringstream message; message << "CFG/GOT filtering: " << nonPltCount << " -> " << nonPltRefs.size() << "; filtered=" << nonPltCount - nonPltRefs.size() << "\n"; progress.Message(message.str()); }
        }

        nidRefs.clear();
        nidRefs.reserve(pltRefs.size() + nonPltRefs.size());
        for (auto& ref : pltRefs) nidRefs.push_back(std::move(ref));
        for (auto& ref : nonPltRefs) nidRefs.push_back(std::move(ref));
    } else {
        { std::ostringstream message; message << "Unused NID filtering: disabled; filtered=0\n"; progress.Message(message.str()); }
    }

    { std::ostringstream message; message << "NID total: " << originalNidCount << " -> " << nidRefs.size() << "; filtered=" << originalNidCount - nidRefs.size() << "\n"; progress.Message(message.str()); }

    auto dynamicRefs = nidRefs;
    std::vector<RelinkPatch> patches;
    auto pltCount = static_cast<std::uint32_t>(dynJmpRelSize / relaEntSize);
    if (unusedFilterLevel == 2) {
        auto compacted = UnusedNidFilter::CompactPlt(originalNidRefs, nidRefs, textSection, textVAddr, elfReader->TranslateVirtualAddress(textVAddr), dynJmpRelOffset);
        dynamicRefs = std::move(compacted.References);
        patches = std::move(compacted.Patches);
        { std::ostringstream message; message << "PLT compaction: " << pltCount << " -> " << compacted.SlotCount << "\n"; progress.Message(message.str()); }
        pltCount = compacted.SlotCount;
    }

    // L4-BOOT2: the redirect hook runs after the unused-NID filter and PLT
    // compaction (so Unused and the reference lists are final) and before the
    // dynamic section is rebuilt (so a repurposed slot can still be re-added).
    std::vector<RelinkPatch> l4Patches;
    {
        const auto l4Requests = L4::SelectRedirectsFromEnvironment();
        if (!l4Requests.empty()) {
            const auto hex = [](const std::uint64_t value) {
                std::ostringstream text;
                text << "0x" << std::hex << value;
                return text.str();
            };

            // Import slots come from the unfiltered references; Unused is the
            // real answer of the unused-NID analysis: a slot is unused only
            // when no surviving reference targets it.
            std::vector<L4::ImportSlot> l4Imports;
            for (const auto& ref : originalNidRefs) {
                if (ref.RelocationTypeValue != R_X86_64_JUMP_SLOT) continue;
                const bool unused = std::none_of(nidRefs.begin(), nidRefs.end(), [&](const NidReference& kept) {
                    return kept.RelocationAddress == ref.RelocationAddress;
                });
                l4Imports.push_back({ref.Nid, ref.RelocationAddress, 0, ref.RelocationTableOffset, unused});
            }

            // Exact starts only: the patch rewrites the first bytes at the
            // redirect VA, so a range that merely contains it is not a bound
            // for that entry.
            const auto functionRange = [&](const std::uint64_t address) -> std::optional<std::pair<std::uint64_t, std::uint64_t>> {
                for (const auto& function : unwindFunctions)
                    if (function.Begin == address && function.End > function.Begin)
                        return std::pair{function.Begin, function.End - function.Begin};
                const auto exported = exportedFunctionSizes.find(address);
                if (exported != exportedFunctionSizes.end())
                    return std::pair{address, exported->second};
                return std::nullopt;
            };
            // L4-DIAG: 0x175FE50 has no exact FDE start and no dynsym export;
            // it lies inside a merged .eh_frame FDE. A containing FDE is still
            // a safe upper bound for the 6-byte entry patch, and the recorded
            // contract size only narrows that bound, never widens it.
            const auto containingFunctionRange = [&](const std::uint64_t address) -> std::optional<std::pair<std::uint64_t, std::uint64_t>> {
                for (const auto& function : unwindFunctions)
                    if (function.Begin < address && address < function.End)
                        return std::pair{function.Begin, function.End - address};
                return std::nullopt;
            };
            const auto entryBytes = [&](const std::uint64_t address, const std::uint64_t size) {
                std::vector<std::uint8_t> bytes;
                for (const auto& [segment, segmentVAddr, segmentFileOffset] : executableSegments) {
                    static_cast<void>(segmentFileOffset);
                    if (address < segmentVAddr || address - segmentVAddr >= segment.size()) continue;
                    const auto offset = static_cast<std::size_t>(address - segmentVAddr);
                    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(size, segment.size() - offset));
                    bytes.assign(segment.begin() + static_cast<std::ptrdiff_t>(offset), segment.begin() + static_cast<std::ptrdiff_t>(offset + count));
                    break;
                }
                return bytes;
            };

            std::vector<L4::FunctionRange> l4Functions;
            for (const auto& request : l4Requests) {
                L4::FunctionRange function{request.Entry->GuestVa, 0, {}, {}, false, {}};
                if (const auto range = functionRange(request.Entry->GuestVa)) {
                    function.Size = range->second;
                    function.EntryBytes = entryBytes(range->first, range->second);
                    function.RangeKnown = true;
                    function.RangeSource = "eh_frame/dynsym";
                } else if (const auto range = containingFunctionRange(request.Entry->GuestVa)) {
                    std::uint64_t size = range->second;
                    function.RangeSource = "eh_frame-containing";
                    if (request.Entry->GuestSize != 0 && request.Entry->GuestSize < size) {
                        size = request.Entry->GuestSize;
                        function.RangeSource = "eh_frame-containing+contract";
                    }
                    function.Size = size;
                    function.EntryBytes = entryBytes(request.Entry->GuestVa, size);
                    function.RangeKnown = true;
                } else if (request.Entry->GuestSize != 0 && !entryBytes(request.Entry->GuestVa, 1).empty()) {
                    // Last resort: the redirect table's contract snapshot. The
                    // address is executable and the entry is a trusted table
                    // entry; the size still only gates the 6-byte patch.
                    function.Size = request.Entry->GuestSize;
                    function.EntryBytes = entryBytes(request.Entry->GuestVa, request.Entry->GuestSize);
                    function.RangeKnown = true;
                    function.RangeSource = "contract";
                }
                function.ExpectedPrefix.assign(request.Entry->ExpectedPrefix.begin(), request.Entry->ExpectedPrefix.end());
                {
                    std::ostringstream message;
                    message << "L4 range " << request.Entry->Name << ": VA " << hex(request.Entry->GuestVa)
                            << " size=" << function.Size << " source=" << (function.RangeKnown ? function.RangeSource : std::string("none")) << "\n";
                    progress.Message(message.str());
                }
                l4Functions.push_back(std::move(function));
            }

            // L4-RUNTIME6: GOT slot for a newly appended JUMP_SLOT import. The
            // slot must be free *and* unreachable: a JUMP_SLOT writes a
            // function address into the slot, so a slot that is a terminator,
            // a table hole or a PLT stub target turns the loader write into a
            // call to the native entry from unrelated code (the wave-24 run C
            // crash: GOT 0xA7EB700 was the -1 terminator of the csu-style
            // pointer walk at 0x400045/0x400062, so the walk called it).
            L4::NewImportSlot newImport;
            const auto pltLayout = ReadPltLayout(executableSegments, gotVAddr, static_cast<std::uint64_t>(dynJmpRelSize / relaEntSize));
            {
                std::uint64_t highest = 0;
                for (const auto& ref : originalNidRefs)
                    if (ref.RelocationTypeValue == R_X86_64_JUMP_SLOT && ref.RelocationAddress > highest)
                        highest = ref.RelocationAddress;
                {
                    std::ostringstream message;
                    message << "L4 PLT layout: " << (pltLayout.Found ? "header " + hex(pltLayout.Header) + " stubs " + std::to_string(pltLayout.StubGotTargets.size()) : std::string("not found")) << "\n";
                    progress.Message(message.str());
                }
                const auto targeted = [&](const FileByteOffset table, const ByteCount size, const std::uint64_t address) {
                    for (ByteCount off = 0; size >= relaEntSize && off <= size - relaEntSize; off += relaEntSize) {
                        if (table > raw.size() || off > raw.size() - table || 8 > raw.size() - table - off) return false;
                        std::uint64_t offset = 0;
                        std::memcpy(&offset, raw.data() + table + off, sizeof(offset));
                        if (offset == address) return true;
                    }
                    return false;
                };
                const auto relocationTarget = [&](const std::uint64_t address) {
                    return targeted(dynRelaOffset, dynRelaSize, address) || targeted(dynJmpRelOffset, dynJmpRelSize, address)
                        || relrRelocations.contains(address);
                };
                // A free slot inside a -1-terminated pointer table is a hole the
                // loader will fill and a downward walk will then call. The
                // nearest sentinel at or above the slot bounds such a table;
                // when everything between is zero or a relocation target, the
                // slot belongs to it and is refused.
                const auto insidePointerTable = [&](const std::uint64_t candidate, const ProgramHeader& segment) {
                    const auto end = segment.MappedAddress + segment.MemorySize;
                    for (std::uint64_t at = candidate; at + 8 <= end; at += 8) {
                        const auto value = ReadImageQword(raw, programHeaders, at);
                        if (!value) return false;
                        if (*value == std::numeric_limits<std::uint64_t>::max()) return true;
                        if (*value == 0 || relocationTarget(at)) continue;
                        return false;
                    }
                    return false;
                };
                const auto slotProblem = [&](const std::uint64_t candidate) -> std::string {
                    const auto writable = std::find_if(programHeaders.begin(), programHeaders.end(), [&](const ProgramHeader& header) {
                        return header.Type == PT_LOAD && (header.Flags & PF_W) != 0
                            && candidate >= header.MappedAddress && candidate - header.MappedAddress < header.MemorySize
                            && 8 <= header.MemorySize - (candidate - header.MappedAddress);
                    });
                    if (writable == programHeaders.end()) return "is not in a writable PT_LOAD";
                    if ((candidate & 7u) != 0) return "is not 8-byte aligned";
                    if (relocationTarget(candidate)) return "is targeted by a relocation";
                    if (pltLayout.Found) {
                        for (std::size_t index = 0; index < pltLayout.StubGotTargets.size(); ++index)
                            if (pltLayout.StubGotTargets[index] == candidate)
                                return "is the GOT target of PLT stub " + std::to_string(index);
                    }
                    const auto value = ReadImageQword(raw, programHeaders, candidate);
                    if (!value) return "has no image bytes";
                    if (*value == std::numeric_limits<std::uint64_t>::max()) return "holds the 0xffffffffffffffff sentinel (a table terminator), not free space";
                    if (*value != 0) return "does not hold zero fill";
                    if (const auto reference = FindRipRelativeReference(executableSegments, candidate))
                        return "is referenced by a RIP-relative operand at " + hex(*reference);
                    if (insidePointerTable(candidate, *writable)) return "lies inside a -1-terminated pointer table";
                    return {};
                };
                if (highest == 0) {
                    newImport.Diagnostic = "no existing JUMP_SLOT import anchors the GOT end";
                } else {
                    const std::uint64_t adjacent = (highest + 8 + 7) & ~std::uint64_t{7};
                    std::uint64_t candidate = adjacent;
                    const std::string problem = slotProblem(candidate);
                    bool usable = problem.empty();
                    if (!usable) {
                        // Search the containing writable segment from its end
                        // downward: the zero-filled tail is outside every table
                        // the image declares, while the bytes right above the
                        // PLT GOT are table data.
                        std::uint64_t alternative = 0;
                        const auto writable = std::find_if(programHeaders.begin(), programHeaders.end(), [&](const ProgramHeader& header) {
                            return header.Type == PT_LOAD && (header.Flags & PF_W) != 0
                                && candidate >= header.MappedAddress && candidate - header.MappedAddress < header.MemorySize;
                        });
                        if (writable != programHeaders.end()) {
                            const auto end = writable->MappedAddress + writable->MemorySize;
                            std::size_t attempts = 0;
                            for (std::uint64_t at = (end - 8) & ~std::uint64_t{7}; at > candidate && attempts < 0x1000; at -= 8, ++attempts) {
                                if (slotProblem(at).empty()) { alternative = at; break; }
                            }
                        }
                        if (alternative == 0) {
                            newImport.Diagnostic = "adjacent slot " + hex(adjacent) + " " + problem + "; no safe slot in the writable segment";
                        } else {
                            newImport.Diagnostic = "adjacent slot " + hex(adjacent) + " " + problem + "; using " + hex(alternative);
                            candidate = alternative;
                            usable = true;
                        }
                    }
                    if (usable) {
                        newImport.Available = true;
                        newImport.GotAddress = candidate;
                    }
                }
                progress.Message("L4 new import slot: " + (newImport.Available ? hex(newImport.GotAddress) : std::string("unavailable"))
                                  + (newImport.Diagnostic.empty() ? std::string{} : " (" + newImport.Diagnostic + ")") + "\n");
            }

            std::set<std::string> l4Libraries(neededLibraries.begin(), neededLibraries.end());
            for (const auto& module : importModules) l4Libraries.insert(module.second);
            auto l4Plan = L4::PlanRedirects(l4Requests, l4Imports, l4Functions, l4Libraries, newImport);
            for (const auto& diagnostic : l4Plan.Diagnostics) progress.Message(diagnostic + "\n");

            const auto overlaps = [](const FileByteOffset left, const std::size_t leftSize, const FileByteOffset right, const std::size_t rightSize) {
                return left < right + rightSize && right < left + leftSize;
            };
            const auto patchOverlaps = [&](const FileByteOffset offset, const std::size_t size) {
                for (const auto* ranges : {&patches, &syscallPatches, &l4Patches})
                    for (const auto& existing : *ranges)
                        if (overlaps(offset, size, existing.Offset, existing.Bytes.size())) return true;
                return false;
            };

            std::size_t applied = 0;
            for (const auto& patch : l4Plan.Patches) {
                const auto rename = std::find_if(l4Plan.Renames.begin(), l4Plan.Renames.end(), [&](const L4::SymbolRename& candidate) { return candidate.ImportIndex == patch.ImportIndex; });
                if (rename == l4Plan.Renames.end()) continue;

                const auto found = std::find_if(executableSegments.begin(), executableSegments.end(), [&](const auto& executable) {
                    return patch.FunctionVa >= std::get<1>(executable) && patch.FunctionVa - std::get<1>(executable) < std::get<0>(executable).size();
                });
                if (found == executableSegments.end()) {
                    progress.Message("L4 patch at " + hex(patch.FunctionVa) + " is outside every executable segment; rename not applied\n");
                    continue;
                }
                const auto& [segmentBytes, segmentVAddr, segmentFileOffset] = *found;
                const auto segmentOffset = patch.FunctionVa - segmentVAddr;
                if (patch.Bytes.size() > segmentBytes.size() - segmentOffset) {
                    progress.Message("L4 patch at " + hex(patch.FunctionVa) + " exceeds its executable segment; rename not applied\n");
                    continue;
                }
                const FileByteOffset fileOffset = segmentFileOffset + segmentOffset;
                if (patchOverlaps(fileOffset, patch.Bytes.size())) {
                    progress.Message("L4 patch at " + hex(patch.FunctionVa) + " overlaps another relink patch; rename not applied\n");
                    continue;
                }

                // The host module exports the NID form of the native symbol
                // (nid_patcher rewrites its .dynsym export), and the Linux
                // loader resolves the executable's DT_NEEDED imports by exact
                // name. Write the NID, not the plain C name: the guest
                // FindSymbol fallback would accept the plain name, the host
                // loader would not. Both sides use the same Nid::ComputeNid.
                const std::string nativeNid = Nid::ComputeNid(std::string(rename->NewSymbol), "");

                if (rename->AppendsImport) {
                    if (pltCount == std::numeric_limits<std::uint32_t>::max()) {
                        progress.Message("L4 PLT slot count overflow; new import not applied\n");
                        continue;
                    }
                    NidReference appended{};
                    appended.Nid = nativeNid;
                    appended.Library = rename->NativeLibrary;
                    appended.RelocationTypeValue = R_X86_64_JUMP_SLOT;
                    appended.RelocationTableOffset = dynJmpRelOffset + static_cast<FileByteOffset>(pltCount) * relaEntSize;
                    appended.RelocationAddress = patch.TargetVa;
                    appended.Function = true;
                    appended.SymbolType = STT_FUNC;
                    // L4-RUNTIME6: install-time verification of the planned
                    // output before the rename is committed. The new GOT slot
                    // must not be a PLT stub target, and the entry patch must
                    // decode back to exactly that slot (or, in import-only
                    // mode, the entry must still hold its original bytes).
                    if (pltLayout.Found && std::find(pltLayout.StubGotTargets.begin(), pltLayout.StubGotTargets.end(), patch.TargetVa) != pltLayout.StubGotTargets.end()) {
                        progress.Message("L4 appended import: new GOT slot " + hex(patch.TargetVa) + " is a PLT stub target; import not applied\n");
                        continue;
                    }
                    if (!patch.Bytes.empty()) {
                        std::uint64_t decoded = 0;
                        if (patch.Bytes.size() == L4::GotJumpSize && patch.Bytes[0] == 0xff && patch.Bytes[1] == 0x25) {
                            std::int32_t displacement = 0;
                            std::memcpy(&displacement, patch.Bytes.data() + 2, sizeof(displacement));
                            decoded = patch.FunctionVa + L4::GotJumpSize + static_cast<std::uint64_t>(static_cast<std::int64_t>(displacement));
                        }
                        if (decoded != patch.TargetVa) {
                            progress.Message("L4 appended import: entry patch at " + hex(patch.FunctionVa) + " does not decode to GOT " + hex(patch.TargetVa) + "; import not applied\n");
                            continue;
                        }
                    } else {
                        const auto function = std::find_if(l4Functions.begin(), l4Functions.end(), [&](const L4::FunctionRange& range) { return range.Address == patch.FunctionVa; });
                        const auto current = entryBytes(patch.FunctionVa, L4::GotJumpSize);
                        if (function == l4Functions.end() || current.size() < L4::GotJumpSize || function->EntryBytes.size() < L4::GotJumpSize
                            || !std::equal(current.begin(), current.end(), function->EntryBytes.begin())) {
                            progress.Message("L4 import-only: entry at " + hex(patch.FunctionVa) + " already differs from the original bytes; import not applied\n");
                            continue;
                        }
                    }
                    ++pltCount;
                    {
                        std::ostringstream message;
                        message << "L4 appended import: " << nativeNid << " ("
                                << (rename->NativeLibrary.empty() ? std::string("?") : rename->NativeLibrary)
                                << ") GOT " << hex(appended.RelocationAddress)
                                << " rela " << hex(appended.RelocationTableOffset) << "\n";
                        progress.Message(message.str());
                    }
                    nidRefs.push_back(appended);
                    dynamicRefs.push_back(std::move(appended));
                    // L4-RUNTIME5: KYTY_L4_TEST_IMPORT_ONLY plans a zero-length
                    // entry patch. The import append above still happens, but
                    // the entry is not rewritten, so there is nothing to
                    // displace, no bytes to write and no trampoline payload to
                    // publish.
                    if (patch.Bytes.empty()) {
                        ++applied;
                        continue;
                    }
                    l4Patches.push_back({fileOffset, patch.Bytes});
                    // L4-RUNTIME2: preserve the displaced entry bytes in the
                    // verified fill right after the function so the runtime can
                    // build a fallback trampoline when the native entry cannot
                    // run. The guest callers discard RAX, so a sentinel return
                    // would leave their output buffer unwritten and they would
                    // build garbage command buffers from it.
                    //
                    // Layout at entry + function size (8 bytes of 0xcc fill):
                    //   'L', <length>, <length displaced entry bytes>
                    // The runtime validates the marker and length; a title
                    // without that fill simply gets no fallback.
                    const auto function = std::find_if(l4Functions.begin(), l4Functions.end(), [&](const L4::FunctionRange& range) { return range.Address == patch.FunctionVa; });
                    if (function == l4Functions.end() || function->EntryBytes.size() < L4::GotJumpSize ||
                        !EntryPrefixEndsAtInstructionBoundary(function->EntryBytes, L4::GotJumpSize)) {
                        progress.Message("L4 fallback: the displaced entry prefix is not a whole instruction sequence; no fallback published\n");
                    } else {
                        constexpr std::size_t FallbackPayloadBytes = 2 + L4::GotJumpSize;
                        const std::uint64_t payloadAddress = patch.FunctionVa + function->Size;
                        const auto payloadOffset = elfReader->TranslateVirtualAddress(payloadAddress);
                        const bool inFile = payloadOffset <= raw.size() && FallbackPayloadBytes <= raw.size() - payloadOffset;
                        const bool fill = inFile && std::all_of(raw.begin() + static_cast<std::ptrdiff_t>(payloadOffset),
                                                               raw.begin() + static_cast<std::ptrdiff_t>(payloadOffset + FallbackPayloadBytes),
                                                               [](const std::uint8_t byte) { return byte == 0xcc; });
                        if (!inFile) progress.Message("L4 fallback: " + hex(payloadAddress) + " has no file bytes; no fallback published\n");
                        else if (!fill) progress.Message("L4 fallback: " + hex(payloadAddress) + " is not 0xcc fill; no fallback published\n");
                        else if (patchOverlaps(payloadOffset, FallbackPayloadBytes)) progress.Message("L4 fallback: " + hex(payloadAddress) + " overlaps another patch; no fallback published\n");
                        else {
                            std::vector<std::uint8_t> payload{'L', static_cast<std::uint8_t>(L4::GotJumpSize)};
                            payload.insert(payload.end(), function->EntryBytes.begin(), function->EntryBytes.begin() + static_cast<std::ptrdiff_t>(L4::GotJumpSize));
                            l4Patches.push_back({payloadOffset, std::move(payload)});
                            progress.Message("L4 fallback: " + hex(payloadAddress) + " holds " + std::to_string(L4::GotJumpSize) + " displaced entry bytes\n");
                        }
                    }
                    ++applied;
                    continue;
                }

                const std::uint64_t gotAddress = l4Imports[rename->ImportIndex].GotAddress;
                const auto targets = [&](const std::vector<NidReference>& references) {
                    return std::any_of(references.begin(), references.end(), [&](const NidReference& ref) { return ref.RelocationAddress == gotAddress; });
                };
                const bool inNidRefs = targets(nidRefs);
                const bool inDynamicRefs = targets(dynamicRefs);
                if (inNidRefs != inDynamicRefs) {
                    progress.Message("L4 import slot " + hex(gotAddress) + " is inconsistent between reference lists; rename not applied\n");
                    continue;
                }
                if (inNidRefs) {
                    for (auto* references : {&nidRefs, &dynamicRefs})
                        for (auto& ref : *references) {
                            if (ref.RelocationAddress != gotAddress) continue;
                            ref.Nid = nativeNid;
                            if (!rename->NativeLibrary.empty()) ref.Library = rename->NativeLibrary;
                        }
                } else {
                    // The slot was filtered out of both lists. Keep it at the
                    // end of the PLT table so the loader still fills its GOT
                    // slot with the native symbol the entry jump targets.
                    const auto original = std::find_if(originalNidRefs.begin(), originalNidRefs.end(), [&](const NidReference& ref) {
                        return ref.RelocationTypeValue == R_X86_64_JUMP_SLOT && ref.RelocationAddress == gotAddress;
                    });
                    if (original == originalNidRefs.end() || pltCount == std::numeric_limits<std::uint32_t>::max()) {
                        progress.Message("L4 import slot " + hex(gotAddress) + " cannot be re-added to the PLT table; rename not applied\n");
                        continue;
                    }
                    NidReference readded = *original;
                    readded.Nid = nativeNid;
                    if (!rename->NativeLibrary.empty()) readded.Library = rename->NativeLibrary;
                    readded.RelocationTableOffset = dynJmpRelOffset + static_cast<FileByteOffset>(pltCount) * relaEntSize;
                    ++pltCount;
                    nidRefs.push_back(readded);
                    dynamicRefs.push_back(std::move(readded));
                }

                // L4-RUNTIME5: import-only mode plans a zero-length entry patch;
                // the rename above is applied but no bytes are written.
                if (!patch.Bytes.empty()) l4Patches.push_back({fileOffset, patch.Bytes});
                ++applied;
            }
            // Applied, not planned: a patch refused above did not rename anything.
            L4::AddStaticallyRedirectedCalls(applied);
            L4::AddGuestMemoryDependenciesRemoved(applied);
            {
                std::ostringstream message;
                message << "L4 redirect: applied=" << applied << "/" << l4Plan.Patches.size() << " " << L4::FormatCounts(L4::SnapshotCounts()) << "\n";
                progress.Message(message.str());
            }
        }
    }

    auto dynSection = dynamicSectionBuilder->BuildDynamicSection(dynamicRefs, neededLibraries, dynJmpRelOffset, pltCount);
    for (const auto& ref : dynamicRefs) {
        if (!ref.Library.empty()) continue;
        if (auto declared = Domain::DeclaredImportModule(ref.Nid, importModules, ownModules); !declared.empty()) dynSection.UnmatchedImportModules.insert(std::move(declared));
    }

    for (const auto& [off, name] : exportedSymbols) {
        const auto* symbol = raw.data() + dynSymTabOffset + off;
        const auto nameOffset = static_cast<std::uint32_t>(dynSection.DynStrData.size());
        dynSection.DynStrData.insert(dynSection.DynStrData.end(), name.begin(), name.end());
        dynSection.DynStrData.push_back(0);
        const auto position = dynSection.DynSymData.size();
        dynSection.DynSymData.insert(dynSection.DynSymData.end(), symbol, symbol + symEntSize);
        std::memcpy(dynSection.DynSymData.data() + position, &nameOffset, sizeof(nameOffset));
    }

    auto appendRela = [&](std::vector<std::uint8_t>& buf, std::uint64_t offset, std::uint64_t info, std::int64_t addend) {
        std::size_t pos = buf.size();
        buf.resize(pos + 24);
        std::memcpy(buf.data() + pos, &offset, 8);
        std::memcpy(buf.data() + pos + 8, &info, 8);
        std::memcpy(buf.data() + pos + 16, &addend, 8);
    };

    auto extractLocal = [&](const FileByteOffset relaOff, const ByteCount relaSize, const bool plt) {
        for (ByteCount off = 0; relaSize >= relaEntSize && off <= relaSize - relaEntSize; off += relaEntSize) {
            const FileByteOffset pos = relaEntryPos(relaOff, off);
            if (!plt && pos >= dynJmpRelOffset && pos - dynJmpRelOffset < dynJmpRelSize)
                continue;
            std::uint64_t rOffset = 0, rInfo = 0;
            std::int64_t rAddend = 0;
            std::memcpy(&rOffset, raw.data() + pos, 8);
            std::memcpy(&rInfo, raw.data() + pos + 8, 8);
            std::memcpy(&rAddend, raw.data() + pos + 16, 8);
            const std::uint32_t symIdx = static_cast<std::uint32_t>(rInfo >> 32);
            const std::uint32_t relType = static_cast<std::uint32_t>(rInfo & 0xffffffff);
            if (relType == R_X86_64_RELATIVE) {
                appendRela(dynSection.RelaData, rOffset, static_cast<std::uint64_t>(R_X86_64_RELATIVE), rAddend);
                continue;
            }
            if (!isTlsRelocation(relType))
                continue;
            std::uint64_t offset = 0;
            if (symIdx != 0) {
                const auto value = definedTlsSymbolValue(symIdx, pos);
                if (!value)
                    continue;
                offset = *value;
            }
            if (!hasNonEmptyTlsSegment)
                throw RelinkerException("TLS relocation in an executable without a non-empty PT_TLS segment", pos);
            if (relType == R_X86_64_DTPMOD64 && rAddend != 0)
                throw RelinkerException("DTPMOD64 relocation has a nonzero addend", pos);
            std::int64_t addend = 0;
            if (relType != R_X86_64_DTPMOD64) {
                if (offset > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                    throw RelinkerException("TLS addend overflow", pos);
                if (rAddend > 0 && offset > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() - rAddend))
                    throw RelinkerException("TLS addend overflow", pos);
                addend = static_cast<std::int64_t>(offset) + rAddend;
            }
            appendRela(dynSection.RelaData, rOffset, static_cast<std::uint64_t>(relType), addend);
        }
    };

    extractLocal(dynRelaOffset, dynRelaSize, false);
    extractLocal(dynJmpRelOffset, dynJmpRelSize, true);
    for (const auto& [target, addend] : relrRelocations)
        appendRela(dynSection.RelaData, target, R_X86_64_RELATIVE, static_cast<std::int64_t>(addend));

    std::vector<CallRegistryEntry> entries;
    entries.reserve(nidRefs.size());
    for (const auto& ref : nidRefs) {
        if (ref.Nid.empty()) continue;
        CallRegistryEntry entry;
        entry.Nid = ref.Nid;
        entry.Library = ref.Library;
        entry.RelocationTypeString = relocationTypeName(ref.RelocationTypeValue);
        entry.RelocationOffset = ref.RelocationTableOffset;
        entry.TargetSection = ".got";
        entry.TargetOffset = ref.RelocationAddress;
        entry.CallSitesResolved = false;
        entry.Weak = ref.Weak;
        entries.push_back(std::move(entry));
    }

    for (std::size_t index = 0; index < executableSegments.size(); ++index) {
        const auto& segmentVAddr = std::get<1>(executableSegments[index]);
        for (auto& entry : entries) {
            auto segmentSites = callSiteResolver->ResolveCallSites(scanSegments[index], segmentVAddr, entry.TargetOffset, 8, segmentUnwindRanges[index]);
            entry.CallSites.insert(entry.CallSites.end(), segmentSites.begin(), segmentSites.end());
            entry.CallSitesResolved = !entry.CallSites.empty();
        }
    }

    patches.insert(patches.end(), std::make_move_iterator(syscallPatches.begin()), std::make_move_iterator(syscallPatches.end()));
    patches.insert(patches.end(), std::make_move_iterator(l4Patches.begin()), std::make_move_iterator(l4Patches.end()));
    progress.Report({Domain::ProgressStage::Imports, {}, 1, 1});
    return RelinkResult{std::move(entries), std::move(programHeaders), std::move(dynSection), gotVAddr, std::move(patches)};
}

}
