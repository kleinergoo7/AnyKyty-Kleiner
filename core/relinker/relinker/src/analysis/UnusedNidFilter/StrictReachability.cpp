#include <relinker/analysis/UnusedNidFilter/StrictReachability.hpp>
#include <codegen/x86/X64InstructionDecoder.hpp>
#include <codegen/CodegenException.hpp>
#include <algorithm>
#include <cstring>
#include <limits>
#include <iterator>
#include <utility>

namespace Relinker::UnusedNidFilter {

namespace {

struct Instruction {
    VirtualAddress Address;
    Codegen::DecodedInstructionInfo Info;
};

struct Region {
    VirtualAddress Begin;
    VirtualAddress End;
    std::vector<VirtualAddress> Edges;
    std::vector<VirtualAddress> Imports;
    std::vector<VirtualAddress> Instructions;
    std::size_t InstructionCount = 0;
    std::size_t IndirectTransfers = 0;
    bool UnknownSegmentAccess = false;
};

bool endsFlow(Codegen::ControlFlowKind kind) {
    using enum Codegen::ControlFlowKind;
    return kind == Return || kind == Trap || kind == UnconditionalJump || kind == IndirectJump;
}

class Analyzer {
public:
    Analyzer(const StrictReachabilityInput& input, bool collectInstructionAddresses)
        : input(input), collectInstructionAddresses(collectInstructionAddresses) {
        importSlots.assign(input.ImportSlots.begin(), input.ImportSlots.end());
        pointers.assign(input.Pointers.begin(), input.Pointers.end());
    }

    StrictReachabilityResult Run() {
        if (input.Text.empty() || input.Text.size() > std::numeric_limits<VirtualAddress>::max() - input.TextVaddr)
            throw RelinkerException("Strict filter: invalid text range");
        if (input.Entries.empty()) throw RelinkerException("Strict filter: no entry points");
        buildRegions();
        buildEdges();
        addressTaken.reserve(pointers.size() + input.Entries.size());
        for (const auto& [slot, target] : pointers) addAddressTaken(target);
        collectDataPointers();
        collectRelativeTables();
        std::sort(addressTaken.begin(), addressTaken.end());
        addressTaken.erase(std::unique(addressTaken.begin(), addressTaken.end()), addressTaken.end());
        std::deque<VirtualAddress> pending;
        std::set<VirtualAddress> live;
        const auto enqueue = [&](VirtualAddress target) {
            if (hasImport(target)) result.ImportSlots.insert(target);
            if (!isCode(target)) return;
            const auto index = ownerIndex(target);
            if (live[index] == 0u) {
                live[index] = 1u;
                ++liveCount;
                pending.push_back(index);
            }
        };
        for (const auto entry : input.Entries) {
            if (!isCode(entry)) throw RelinkerException("Strict filter: entry point lies outside code", entry);
            enqueue(entry);
        }
        for (const auto root : addressTaken) enqueue(root);
        bool unknownSegmentAccess = false;
        while (!pending.empty()) {
            const auto index = pending.back();
            pending.pop_back();
            const auto& region = regions[index];
            result.InstructionCount += region.InstructionCount;
            if (collectInstructionAddresses)
                result.Instructions.insert(region.Instructions.begin(), region.Instructions.end());
            result.ImportSlots.insert(region.Imports.begin(), region.Imports.end());
            unknownSegmentAccess |= region.UnknownSegmentAccess;
            result.IndirectTransfers += region.IndirectTransfers;
            for (const auto target : region.Edges) enqueue(target);
        }
        if (unknownSegmentAccess) result.ImportSlots = input.ImportSlots;
        result.LiveRegions = live.size();
        result.TotalRegions = regions.size();
        result.AddressTakenRoots = addressTaken.size();
        return result;
    }

private:
    const StrictReachabilityInput& input;
    bool collectInstructionAddresses;
    Codegen::X64InstructionDecoder decoder;
    std::map<VirtualAddress, Region> regions;
    std::vector<VirtualAddress> addressTaken;
    std::set<VirtualAddress> tableBases;
    StrictReachabilityResult result;
    Region* lastOwner = nullptr;

    bool isCode(VirtualAddress address) const {
        return address >= input.TextVaddr && address - input.TextVaddr < input.Text.size();
    }

    Region& owner(VirtualAddress address) {
        if (lastOwner != nullptr && address >= lastOwner->Begin && address < lastOwner->End) return *lastOwner;
        auto position = regions.upper_bound(address);
        if (position == regions.begin() || std::prev(position)->second.End <= address)
            throw RelinkerException("Strict filter: code address has no region", address);
        lastOwner = &std::prev(position)->second;
        return *lastOwner;
    }

    Instruction decode(VirtualAddress address, VirtualAddress end) const {
        const auto offset = static_cast<std::size_t>(address - input.TextVaddr);
        Codegen::DecodedInstructionInfo info;
        try {
            info = decoder.DecodeInstruction(input.Text.data() + offset, static_cast<std::size_t>(end - address));
        } catch (const Codegen::CodegenException& error) {
            throw RelinkerException(std::string("Strict filter: ") + error.what(), address);
        }
        if (info.Length == 0 || info.Length > end - address) throw RelinkerException("Strict filter: instruction crosses a region boundary", address);
        return {address, info};
    }

    VirtualAddress trailingZeroStart(VirtualAddress begin, VirtualAddress end) const {
        auto pos = input.Text.data() + static_cast<std::ptrdiff_t>(end - input.TextVaddr);
        const auto first = input.Text.data() + static_cast<std::ptrdiff_t>(begin - input.TextVaddr);
        while (pos != first && *(pos - 1) == 0) --pos;
        return input.TextVaddr + static_cast<VirtualAddress>(pos - input.Text.data());
    }

    void addGap(VirtualAddress begin, VirtualAddress end) {
        const auto effectiveEnd = trailingZeroStart(begin, end);
        VirtualAddress regionBegin = begin;
        for (auto address = begin; address < effectiveEnd;) {
            const auto instruction = decode(address, end);
            address += instruction.Info.Length;
            if (endsFlow(instruction.Info.FlowKind)) {
                regions.push_back(Region{regionBegin, address, {}, {}, {}});
                regionBegin = address;
            }
        }
        if (regionBegin != end) regions.push_back(Region{regionBegin, end, {}, {}, {}});
    }

    void buildRegions() {
        auto functions = input.Functions;
        std::sort(functions.begin(), functions.end(), [](const auto& left, const auto& right) { return left.Begin < right.Begin; });
        regions.reserve(functions.size() * 2u + 16u);
        auto previousEnd = input.TextVaddr;
        const auto textEnd = input.TextVaddr + input.Text.size();
        for (const auto& function : functions) {
            if (function.Begin < previousEnd || function.End <= function.Begin || function.End > textEnd)
                throw RelinkerException("Strict filter: invalid or overlapping function range", function.Begin);
            addGap(previousEnd, function.Begin);
            Region region{function.Begin, function.End, {}, {}, {}};
            region.Edges = function.ExtraTargets;
            regions.push_back(std::move(region));
            previousEnd = function.End;
        }
        addGap(previousEnd, textEnd);
    }

    void addAddressTaken(VirtualAddress target) {
        if (isCode(target) || input.ImportSlots.contains(target)) addressTaken.push_back(target);
    }

    void buildEdges() {
        for (auto& [begin, region] : regions) {
            const auto effectiveEnd = trailingZeroStart(begin, region.End);
            Codegen::ControlFlowKind lastFlow = Codegen::ControlFlowKind::Sequential;
            auto address = begin;
            while (address < effectiveEnd) {
                const auto instruction = decode(address, region.End);
                const auto& info = instruction.Info;
                const auto next = address + info.Length;
                const auto offset = static_cast<std::size_t>(address - input.TextVaddr);
                region.Instructions.push_back(address);
                if (info.SegmentPrefix != 0 && info.HasMemoryOperand) region.UnknownSegmentAccess = true;
                if (info.HasBranchTarget && !info.HasRipRelativeDisp) {
                    if ((info.BranchDisp < 0 && next < static_cast<VirtualAddress>(-info.BranchDisp))
                        || (info.BranchDisp > 0 && std::numeric_limits<VirtualAddress>::max() - next < static_cast<VirtualAddress>(info.BranchDisp)))
                        throw RelinkerException("Strict filter: direct branch leaves code", address);
                    const auto target = next + static_cast<VirtualAddress>(info.BranchDisp);
                    if (!isCode(target)) throw RelinkerException("Strict filter: direct branch leaves code", address);
                    region.Edges.push_back(target);
                }
                if (info.HasRipRelativeDisp) {
                    std::int32_t displacement = 0;
                    std::memcpy(&displacement, input.Text.data() + offset + info.RipRelativeDispOffset, sizeof(displacement));
                    auto target = next + static_cast<VirtualAddress>(static_cast<std::int64_t>(displacement));
                    if (info.AddressSize32) target = static_cast<std::uint32_t>(target);
                    if (info.SegmentPrefix == 0 || !info.HasMemoryOperand) {
                        if (input.ImportSlots.contains(target)) region.Imports.insert(target);
                        if (!info.IsTwoByteOpcode && info.Opcode == 0x8D) {
                            addAddressTaken(target);
                            tableBases.insert(target);
                        }
                        if (const auto pointer = input.Pointers.find(target); pointer != input.Pointers.end()) region.Edges.insert(pointer->second);
                    }
                }
                using enum Codegen::ControlFlowKind;
                if (info.FlowKind == IndirectCall || info.FlowKind == IndirectJump || ((info.FlowKind == Call || info.FlowKind == UnconditionalJump) && info.HasRipRelativeDisp)) ++region.IndirectTransfers;
                if (!info.IsTwoByteOpcode && ((info.Opcode >= 0xB8 && info.Opcode <= 0xBF) || info.Opcode == 0x68 || info.Opcode == 0xC7)) {
                    for (const auto width : {4u, 8u}) {
                        if (info.Length <= width) continue;
                        std::uint64_t value = 0;
                        std::memcpy(&value, input.Text.data() + offset + info.Length - width, width);
                        addAddressTaken(value);
                    }
                }
                lastFlow = info.FlowKind;
                address = next;
            }
            if (address < region.End) lastFlow = Codegen::ControlFlowKind::Sequential;
            if (!endsFlow(lastFlow) && isCode(region.End)) region.Edges.insert(region.End);
        }
    }

    void collectDataPointers() {
        for (const auto& data : input.Data) {
            for (std::size_t offset = 0; offset + 8 <= data.Bytes.size(); ++offset) {
                std::uint64_t target;
                std::memcpy(&target, data.Bytes.data() + offset, sizeof(target));
                addAddressTaken(target);
            }
        }
    }

    void collectRelativeTables() {
        std::sort(tableBases.begin(), tableBases.end());
        tableBases.erase(std::unique(tableBases.begin(), tableBases.end()), tableBases.end());
        for (const auto base : tableBases) {
            for (auto slot = base; input.ImportSlots.contains(slot) || input.Pointers.contains(slot); slot += sizeof(std::uint64_t)) addAddressTaken(slot);
            for (const auto target : ReadRelativeTableTargets(input.Data, base, input.TextVaddr, input.Text.size())) addAddressTaken(target);
        }
    }
};

}

StrictReachabilityResult AnalyzeStrictReachability(const StrictReachabilityInput& input) {
    return AnalyzeStrictReachability(input, true);
}

StrictReachabilityResult AnalyzeStrictReachability(const StrictReachabilityInput& input, bool collectInstructionAddresses) {
    return Analyzer(input, collectInstructionAddresses).Run();
}

std::vector<VirtualAddress> ReadRelativeTableTargets(const std::vector<StrictDataRegion>& data, VirtualAddress base, VirtualAddress textVaddr, std::size_t textSize) {
    std::vector<VirtualAddress> targets;
    if (textSize == 0 || textSize > std::numeric_limits<VirtualAddress>::max() - textVaddr) {
        throw RelinkerException("Strict filter: invalid text range");
    }
    for (const auto& region : data) {
        if (base < region.Address || base - region.Address >= region.Bytes.size()) continue;
        for (auto offset = static_cast<std::size_t>(base - region.Address); offset + 4 <= region.Bytes.size(); offset += 4) {
            std::int32_t displacement;
            std::memcpy(&displacement, region.Bytes.data() + offset, sizeof(displacement));
            const auto target = base + static_cast<std::uint64_t>(static_cast<std::int64_t>(displacement));
            if (target < textVaddr || target - textVaddr >= textSize) break;
            targets.push_back(target);
        }
    }
    return targets;
}

std::vector<VirtualAddress> ReadRelativeTableTargets(const std::vector<StrictDataRegion>& data, VirtualAddress base, VirtualAddress textVaddr, std::size_t textSize) {
    std::vector<VirtualAddress> targets;
    if (textSize == 0 || textSize > std::numeric_limits<VirtualAddress>::max() - textVaddr) {
        throw RelinkerException("Strict filter: invalid text range");
    }
    for (const auto& region : data) {
        if (base < region.Address || base - region.Address >= region.Bytes.size()) continue;
        for (auto offset = static_cast<std::size_t>(base - region.Address); offset + 4 <= region.Bytes.size(); offset += 4) {
            std::int32_t displacement;
            std::memcpy(&displacement, region.Bytes.data() + offset, sizeof(displacement));
            const auto target = base + static_cast<std::uint64_t>(static_cast<std::int64_t>(displacement));
            if (target < textVaddr || target - textVaddr >= textSize) break;
            targets.push_back(target);
        }
    }
    return targets;
}

}
