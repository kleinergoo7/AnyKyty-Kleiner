#include "prx/libSceAgcDriver/Execution/include/FrameCapture.hpp"
#include <zstd.h>
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>

namespace AgcDriver {
namespace {

static_assert(std::endian::native == std::endian::little, "frame captures are stored in little-endian order");

constexpr std::size_t ChunkHeaderBytes = 64;

void requireCapture(bool condition, std::string_view reason) {
    if (!condition) throw std::runtime_error("frame capture: " + std::string(reason));
}

class Encoder {
public:
    template <typename TValue>
    void Put(TValue value) {
        const auto at = bytes.size();
        bytes.resize(at + sizeof(TValue));
        std::memcpy(bytes.data() + at, &value, sizeof(TValue));
    }

    std::vector<std::byte> bytes;
};

class Decoder {
public:
    explicit Decoder(std::span<const std::byte> bytes) : bytes(bytes) {}

    template <typename TValue>
    TValue Take(const char* what) {
        requireCapture(sizeof(TValue) <= bytes.size() - at, std::string("record ends inside ") + what);
        TValue value{};
        std::memcpy(&value, bytes.data() + at, sizeof(TValue));
        at += sizeof(TValue);
        return value;
    }

    std::size_t Count(std::size_t elementBytes, const char* what) {
        const auto count = Take<std::uint32_t>(what);
        requireCapture(count <= (bytes.size() - at) / elementBytes, std::string("count of ") + what + " exceeds its record");
        return count;
    }

    bool Done() const { return at == bytes.size(); }

private:
    std::span<const std::byte> bytes;
    std::size_t at = 0;
};

void putRegisters(Encoder& encoder, const std::vector<ShaderRegister>& registers) {
    encoder.Put(static_cast<std::uint32_t>(registers.size()));
    for (const auto& value : registers) {
        encoder.Put(value.offset);
        encoder.Put(value.value);
    }
}

std::vector<ShaderRegister> takeRegisters(Decoder& decoder) {
    std::vector<ShaderRegister> registers(decoder.Count(8, "registers"));
    for (auto& value : registers) {
        value.offset = decoder.Take<std::uint32_t>("register offset");
        value.value = decoder.Take<std::uint32_t>("register value");
    }
    return registers;
}

std::vector<std::byte> encodeCall(const FrameCall& call) {
    Encoder encoder;
    encoder.Put(call.ordinal);
    encoder.Put(call.timeNs);
    encoder.Put(call.thread);
    encoder.Put(call.accepted);
    encoder.Put(call.completed);
    encoder.Put(call.queue);
    encoder.Put(call.flags);
    encoder.Put(static_cast<std::uint32_t>(call.cpuFlip ? 1u : 0u));
    encoder.Put(call.address);
    encoder.Put(call.size);
    encoder.Put(static_cast<std::uint32_t>(call.values.size()));
    for (const auto value : call.values) encoder.Put(value);
    putRegisters(encoder, call.context);
    putRegisters(encoder, call.primitive);
    return std::move(encoder.bytes);
}

FrameCall decodeCall(FrameCallKind kind, std::span<const std::byte> payload) {
    Decoder decoder(payload);
    FrameCall call;
    call.kind = kind;
    call.ordinal = decoder.Take<std::uint64_t>("ordinal");
    call.timeNs = decoder.Take<std::uint64_t>("time");
    call.thread = decoder.Take<std::uint64_t>("thread");
    call.accepted = decoder.Take<std::uint64_t>("accepted serial");
    call.completed = decoder.Take<std::uint64_t>("completed serial");
    call.queue = decoder.Take<std::uint32_t>("queue");
    call.flags = decoder.Take<std::uint32_t>("flags");
    const auto cpuFlip = decoder.Take<std::uint32_t>("cpu flip");
    requireCapture(cpuFlip <= 1, "cpu flip is not 0 or 1");
    call.cpuFlip = cpuFlip == 1;
    call.address = decoder.Take<std::uint64_t>("address");
    call.size = decoder.Take<std::uint64_t>("size");
    call.values.resize(decoder.Count(8, "values"));
    for (auto& value : call.values) value = decoder.Take<std::uint64_t>("value");
    call.context = takeRegisters(decoder);
    call.primitive = takeRegisters(decoder);
    requireCapture(decoder.Done(), "call record has trailing bytes");
    return call;
}

bool knownCall(std::uint32_t kind) {
    return kind >= static_cast<std::uint32_t>(FrameCallKind::RegisterShader) && kind <= static_cast<std::uint32_t>(FrameCallKind::Present);
}

std::vector<std::byte> readFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    requireCapture(file.is_open(), "cannot open " + path.string());
    std::vector<std::byte> bytes;
    file.seekg(0, std::ios::end);
    bytes.resize(static_cast<std::size_t>(file.tellg()));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    requireCapture(file.good() || bytes.empty(), "cannot read " + path.string());
    return bytes;
}

bool hasMagic(std::span<const std::byte> bytes, std::string_view magic) {
    return bytes.size() >= magic.size() && std::memcmp(bytes.data(), magic.data(), magic.size()) == 0;
}

void requireMagic(std::span<const std::byte> bytes, std::string_view magic, const std::filesystem::path& path) {
    requireCapture(hasMagic(bytes, magic), path.string() + " is not a frame capture file");
}

struct Run {
    std::uint64_t address;
    std::span<const std::byte> bytes;
};

}

std::uint64_t ReadAroundRanges(std::uint64_t address, std::span<std::byte> bytes, std::span<const std::pair<std::uint64_t, std::uint64_t>> skipped, GuestRead read) {
    auto cursor = address;
    const auto end = address + bytes.size();
    std::uint64_t zeroed = 0;
    for (const auto& [begin, size] : skipped) {
        const auto skip = std::max(begin, cursor);
        const auto stop = std::min(begin + size, end);
        if (stop <= skip) continue;
        read(cursor, bytes.subspan(static_cast<std::size_t>(cursor - address), static_cast<std::size_t>(skip - cursor)));
        std::memset(bytes.data() + (skip - address), 0, static_cast<std::size_t>(stop - skip));
        zeroed += stop - skip;
        cursor = stop;
    }
    read(cursor, bytes.subspan(static_cast<std::size_t>(cursor - address)));
    return zeroed;
}

bool AllZero(std::span<const std::byte> bytes) {
    constexpr std::size_t Word = sizeof(std::uint64_t);
    std::size_t at = 0;
    for (; at + Word <= bytes.size(); at += Word) {
        std::uint64_t value = 0;
        std::memcpy(&value, bytes.data() + at, Word);
        if (value != 0) return false;
    }
    return std::all_of(bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.end(), [](std::byte value) { return value == std::byte{0}; });
}

std::string_view FrameCallName(FrameCallKind kind) {
    switch (kind) {
    case FrameCallKind::RegisterShader: return "register-shader";
    case FrameCallKind::ResolveShaderAbi: return "resolve-shader-abi";
    case FrameCallKind::ResolveGraphicsAbi: return "resolve-graphics-abi";
    case FrameCallKind::ResolveGraphicsStagesAbi: return "resolve-graphics-stages-abi";
    case FrameCallKind::RegisterVideoOutput: return "register-video-output";
    case FrameCallKind::UnregisterVideoOutput: return "unregister-video-output";
    case FrameCallKind::SetTessellationFactorRing: return "set-tf-ring";
    case FrameCallKind::Submit: return "submit";
    case FrameCallKind::Flip: return "flip";
    case FrameCallKind::ReserveEopFlip: return "reserve-eop-flip";
    case FrameCallKind::Suspend: return "suspend";
    case FrameCallKind::Memory: return "memory";
    case FrameCallKind::FrameStart: return "frame-start";
    case FrameCallKind::End: return "end";
    case FrameCallKind::DisplayBuffer: return "display-buffer";
    case FrameCallKind::PipelineKey: return "pipeline-key";
    case FrameCallKind::DescriptorState: return "descriptor-state";
    case FrameCallKind::ResourceState: return "resource-state";
    case FrameCallKind::SparseBind: return "sparse-bind";
    case FrameCallKind::SyncState: return "sync-state";
    case FrameCallKind::ShaderCapture: return "shader-capture";
    case FrameCallKind::RangeAccess: return "range-access";
    case FrameCallKind::RegisterWrite: return "register-write";
    case FrameCallKind::CommandBuffer: return "command-buffer";
    case FrameCallKind::Present: return "present";
    }
    throw std::runtime_error("frame capture: unknown call kind " + std::to_string(static_cast<std::uint32_t>(kind)));
}

namespace {

constexpr std::size_t SparseFixedValues = 10;

std::uint64_t ValueOr(const FrameCall& call, std::size_t index) {
    return index < call.values.size() ? call.values[index] : 0;
}

std::string_view TrimJson(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\n' || value.front() == '\r' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ',' || value.back() == ' ' || value.back() == '\n' || value.back() == '\r' || value.back() == '\t')) value.remove_suffix(1);
    return value;
}

std::string_view JsonField(std::string_view object, std::string_view key) {
    const std::string quoted = "\"" + std::string(key) + "\":";
    const auto at = object.find(quoted);
    if (at == std::string_view::npos) return {};
    return TrimJson(object.substr(at + quoted.size()));
}

std::optional<std::uint64_t> JsonNumber(std::string_view object, std::string_view key) {
    auto value = JsonField(object, key);
    if (value.empty()) return std::nullopt;
    std::uint64_t parsed = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (result.ec != std::errc{}) return std::nullopt;
    return parsed;
}

std::string JsonString(std::string_view object, std::string_view key) {
    auto value = JsonField(object, key);
    if (value.size() < 2 || value.front() != '"') return {};
    std::string result;
    for (std::size_t at = 1; at < value.size(); ++at) {
        const char character = value[at];
        if (character == '"') break;
        if (character == '\\' && at + 1 < value.size()) {
            ++at;
            switch (value[at]) {
            case 'n': result += '\n'; break;
            case 'r': result += '\r'; break;
            case 't': result += '\t'; break;
            default: result += value[at]; break;
            }
            continue;
        }
        result += character;
    }
    return result;
}

std::string_view JsonObject(std::string_view text, std::string_view key) {
    const std::string quoted = "\"" + std::string(key) + "\":";
    const auto at = text.find(quoted);
    if (at == std::string_view::npos) return {};
    auto value = TrimJson(text.substr(at + quoted.size()));
    if (value.empty() || value.front() != '{') return {};
    bool inString = false;
    bool escaped = false;
    int depth = 0;
    for (std::size_t index = 0; index < value.size(); ++index) {
        const char character = value[index];
        if (inString) {
            if (escaped) escaped = false;
            else if (character == '\\') escaped = true;
            else if (character == '"') inString = false;
            continue;
        }
        if (character == '"') inString = true;
        else if (character == '{') ++depth;
        else if (character == '}') {
            if (--depth == 0) return value.substr(1, index - 1);
        }
    }
    return {};
}

std::array<std::uint8_t, 16> ParseUuid(std::string_view text) {
    std::array<std::uint8_t, 16> uuid{};
    if (text.size() < uuid.size() * 2) return uuid;
    for (std::size_t index = 0; index < uuid.size(); ++index) {
        const auto hex = [](char character) -> int {
            if (character >= '0' && character <= '9') return character - '0';
            if (character >= 'a' && character <= 'f') return character - 'a' + 10;
            if (character >= 'A' && character <= 'F') return character - 'A' + 10;
            return -1;
        };
        const auto high = hex(text[index * 2]);
        const auto low = hex(text[index * 2 + 1]);
        if (high < 0 || low < 0) return {};
        uuid[index] = static_cast<std::uint8_t>((high << 4) | low);
    }
    return uuid;
}

std::string EscapeJson(std::string_view value) {
    std::string out;
    for (const auto character : value) {
        switch (character) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(character) < 0x20) break;
            out += character;
            break;
        }
    }
    return out;
}

}

FrameSparseBindRecord DecodeSparseBind(const FrameCall& call) {
    if (call.kind != FrameCallKind::SparseBind || call.values.size() < SparseFixedValues) {
        throw std::runtime_error("frame capture: a sparse-bind record is missing its payload");
    }
    FrameSparseBindRecord record;
    record.resourceKind = static_cast<FrameSparseResourceKind>(ValueOr(call, 0));
    if (static_cast<std::uint64_t>(record.resourceKind) > static_cast<std::uint64_t>(FrameSparseResourceKind::Image)) {
        throw std::runtime_error("frame capture: a sparse-bind record has an unknown resource kind");
    }
    record.resourceId = ValueOr(call, 1);
    record.address = ValueOr(call, 2);
    record.bytes = ValueOr(call, 3);
    record.pageSize = ValueOr(call, 4);
    record.bindingId = ValueOr(call, 5);
    record.offset = ValueOr(call, 6);
    record.virtualPages = ValueOr(call, 7);
    record.queueFamily = static_cast<std::uint32_t>(ValueOr(call, 8));
    record.flags = static_cast<std::uint32_t>(ValueOr(call, 9));
    record.supersededGroup = ValueOr(call, 10);
    return record;
}

FrameMemoryRecord DecodeMemoryCall(const FrameCall& call) {
    if (call.kind != FrameCallKind::Memory || call.values.empty()) {
        throw std::runtime_error("frame capture: a memory call is missing its group");
    }
    FrameMemoryRecord record;
    record.group = call.values[0];
    record.completed = call.values.size() > 1 ? call.values[1] : 0;
    record.flags = call.flags;
    return record;
}

FrameIndirectArguments DecodeShaderCaptureIndirect(const FrameCall& call, std::uint32_t callsVersion) {
    if (call.kind != FrameCallKind::ShaderCapture || call.values.size() < 26) {
        throw std::runtime_error("frame capture: a shader-capture record is missing its fixed fields");
    }
    FrameIndirectArguments args;
    args.sourceAddress = call.values[16];
    for (std::size_t index = 0; index < 3; ++index) {
        args.words[index] = static_cast<std::uint32_t>(call.values[17 + index]);
        args.groups[index] = static_cast<std::uint32_t>(call.values[7 + index]);
        args.threads[index] = static_cast<std::uint32_t>(call.values[10 + index]);
        args.dispatchThreads[index] = static_cast<std::uint32_t>(call.values[13 + index]);
    }
    if (args.sourceAddress != 0) args.flags |= FrameIndirectFlags::SourceAddress;
    if (args.groups != std::array<std::uint32_t, 3>{} || args.threads != std::array<std::uint32_t, 3>{} ||
        args.dispatchThreads != std::array<std::uint32_t, 3>{}) {
        args.flags |= FrameIndirectFlags::ResolvedShape;
    }
    // Calls format 3 did not have the indirect extension. Its values[26+] are
    // user-data, so they must not be interpreted as source length/word count.
    if (callsVersion >= 4) {
        if (call.values.size() > 26) args.sourceBytes = call.values[26];
        if (call.values.size() > 27) args.wordCount = std::min<std::uint32_t>(static_cast<std::uint32_t>(call.values[27]), 5u);
        if (call.values.size() > 28) args.flags |= static_cast<std::uint32_t>(call.values[28]);
        for (std::size_t index = 3; index < args.words.size() && call.values.size() > 17 + index; ++index) {
            args.words[index] = static_cast<std::uint32_t>(call.values[17 + index]);
        }
    }
    for (std::uint32_t index = 0; index < args.wordCount && 29 + index < call.values.size(); ++index) {
        args.words[index] = static_cast<std::uint32_t>(call.values[29 + index]);
    }
    if (args.wordCount != 0) args.flags |= FrameIndirectFlags::CapturedBytes;
    if (args.sourceBytes != 0 && args.wordCount == 0) args.flags |= FrameIndirectFlags::BytesInMemory;
    return args;
}

namespace {

std::uint64_t CaptureRangeNumber(std::string_view text, const char* what) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    if (text.empty()) throw std::runtime_error(std::string("frame capture: empty ") + what);
    int base = 10;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        text.remove_prefix(2);
    }
    if (text.empty()) throw std::runtime_error(std::string("frame capture: invalid ") + what);
    std::uint64_t value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) {
        throw std::runtime_error(std::string("frame capture: invalid ") + what + " " + std::string(text));
    }
    return value;
}

std::vector<FrameCaptureRange> MergeCaptureRanges(std::vector<FrameCaptureRange> ranges) {
    std::ranges::sort(ranges, {}, &FrameCaptureRange::address);
    std::vector<FrameCaptureRange> merged;
    for (const auto& range : ranges) {
        if (range.bytes == 0) continue;
        if (!merged.empty() && range.address <= merged.back().address + merged.back().bytes) {
            const auto end = std::max(merged.back().address + merged.back().bytes, range.address + range.bytes);
            merged.back().bytes = end - merged.back().address;
            continue;
        }
        merged.push_back(range);
    }
    return merged;
}

}

std::vector<FrameCaptureRange> ParseFrameCaptureRanges(std::string_view text) {
    std::vector<FrameCaptureRange> ranges;
    while (!text.empty()) {
        const auto separator = text.find(';');
        auto entry = text.substr(0, separator);
        text = separator == std::string_view::npos ? std::string_view{} : text.substr(separator + 1);
        while (!entry.empty() && (entry.front() == ' ' || entry.front() == '\t')) entry.remove_prefix(1);
        while (!entry.empty() && (entry.back() == ' ' || entry.back() == '\t')) entry.remove_suffix(1);
        if (entry.empty()) continue;
        const auto plus = entry.find('+');
        if (plus == std::string_view::npos) {
            throw std::runtime_error("frame capture: APS5_FRAME_CAPTURE_RANGES entry is not address+size");
        }
        FrameCaptureRange range;
        range.address = CaptureRangeNumber(entry.substr(0, plus), "capture range address");
        range.bytes = CaptureRangeNumber(entry.substr(plus + 1), "capture range size");
        if (range.bytes == 0) throw std::runtime_error("frame capture: APS5_FRAME_CAPTURE_RANGES has a zero-sized range");
        if (range.address > std::numeric_limits<std::uint64_t>::max() - range.bytes) {
            throw std::runtime_error("frame capture: APS5_FRAME_CAPTURE_RANGES range overflows");
        }
        ranges.push_back(range);
    }
    return ranges;
}

std::optional<FrameCaptureRange> IntersectFrameCaptureRange(const FrameCaptureRange& first, const FrameCaptureRange& second) {
    if (first.bytes == 0 || second.bytes == 0) return std::nullopt;
    if (first.address > std::numeric_limits<std::uint64_t>::max() - first.bytes ||
        second.address > std::numeric_limits<std::uint64_t>::max() - second.bytes) {
        return std::nullopt;
    }
    const auto begin = std::max(first.address, second.address);
    const auto end = std::min(first.address + first.bytes, second.address + second.bytes);
    if (begin >= end) return std::nullopt;
    return FrameCaptureRange{begin, end - begin};
}

std::vector<FrameCaptureRange> WatchedFrameCaptureOverlaps(std::uint64_t address, std::uint64_t bytes,
                                                           std::span<const FrameCaptureRange> watched) {
    std::vector<FrameCaptureRange> overlaps;
    if (bytes == 0 || address > std::numeric_limits<std::uint64_t>::max() - bytes) return overlaps;
    const auto merged = MergeCaptureRanges(std::vector<FrameCaptureRange>(watched.begin(), watched.end()));
    for (const auto& range : merged) {
        if (const auto overlap = IntersectFrameCaptureRange({address, bytes}, range)) overlaps.push_back(*overlap);
    }
    return overlaps;
}

void AppendUncoveredFrameCaptureRanges(std::span<const FrameCaptureRange> watched,
                                       std::span<const FrameCaptureRange> covered,
                                       std::vector<FrameCaptureRange>& result) {
    const auto mergedCovered = MergeCaptureRanges(std::vector<FrameCaptureRange>(covered.begin(), covered.end()));
    for (const auto& range : MergeCaptureRanges(std::vector<FrameCaptureRange>(watched.begin(), watched.end()))) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> gaps{{range.address, range.address + range.bytes}};
        for (const auto& cover : mergedCovered) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> next;
            const auto coverEnd = cover.address + cover.bytes;
            for (const auto& [begin, end] : gaps) {
                if (coverEnd <= begin || cover.address >= end) {
                    next.emplace_back(begin, end);
                    continue;
                }
                if (cover.address > begin) next.emplace_back(begin, cover.address);
                if (coverEnd < end) next.emplace_back(coverEnd, end);
            }
            gaps = std::move(next);
            if (gaps.empty()) break;
        }
        for (const auto& [begin, end] : gaps) {
            if (end > begin) result.push_back({begin, end - begin});
        }
    }
}

FrameRangeAccessRecord DecodeRangeAccess(const FrameCall& call) {
    if (call.kind != FrameCallKind::RangeAccess || call.values.size() < 11) {
        throw std::runtime_error("frame capture: a range-access record is missing its payload");
    }
    FrameRangeAccessRecord record;
    record.shaderHash = ValueOr(call, 0);
    record.moduleId = ValueOr(call, 1);
    record.operation = static_cast<std::uint32_t>(ValueOr(call, 2));
    record.stage = static_cast<std::uint32_t>(ValueOr(call, 3));
    record.descriptorKind = static_cast<std::uint32_t>(ValueOr(call, 4));
    record.descriptorIndex = static_cast<std::uint32_t>(ValueOr(call, 5));
    record.address = ValueOr(call, 6);
    record.bytes = ValueOr(call, 7);
    record.direction = static_cast<FrameRangeDirection>(ValueOr(call, 8));
    if (static_cast<std::uint32_t>(record.direction) > static_cast<std::uint32_t>(FrameRangeDirection::ReadWrite)) {
        throw std::runtime_error("frame capture: a range-access record has an unknown direction");
    }
    record.flags = static_cast<std::uint32_t>(ValueOr(call, 9));
    record.shaderOrdinal = ValueOr(call, 10);
    return record;
}

bool FrameRegisterIsFsr(FrameRegisterSpace space, std::uint32_t offset) {
    if (space == FrameRegisterSpace::Context) {
        return offset == FrameRegisterOffsets::PaScFsrEnable || offset == FrameRegisterOffsets::FsrRecursions0 ||
               offset == FrameRegisterOffsets::FsrRecursions1;
    }
    if (space != FrameRegisterSpace::Uconfig) return false;
    return (offset >= FrameRegisterOffsets::FsrWindowLeft && offset <= FrameRegisterOffsets::FsrWindowLeft + 1) ||
           (offset >= FrameRegisterOffsets::FsrControlPointsLeftX && offset <= FrameRegisterOffsets::FsrControlPointsLeftX + 3) ||
           (offset >= FrameRegisterOffsets::FsrControlPointsLeftY && offset <= FrameRegisterOffsets::FsrControlPointsLeftY + 3) ||
           (offset >= FrameRegisterOffsets::FsrAlphaLeftX && offset <= FrameRegisterOffsets::FsrAlphaLeftX + 1) ||
           (offset >= FrameRegisterOffsets::FsrAlphaLeftY && offset <= FrameRegisterOffsets::FsrAlphaLeftY + 1);
}

bool FrameRegisterIsFsrWindow(FrameRegisterSpace space, std::uint32_t offset) {
    return space == FrameRegisterSpace::Uconfig &&
           (offset == FrameRegisterOffsets::FsrWindowLeft || offset == FrameRegisterOffsets::FsrWindowRight);
}

FrameRegisterWriteRecord DecodeRegisterWrite(const FrameCall& call) {
    if (call.kind != FrameCallKind::RegisterWrite || call.values.size() < 6) {
        throw std::runtime_error("frame capture: a register-write record is missing its payload");
    }
    FrameRegisterWriteRecord record;
    record.space = static_cast<FrameRegisterSpace>(ValueOr(call, 0));
    if (static_cast<std::uint32_t>(record.space) > static_cast<std::uint32_t>(FrameRegisterSpace::Queue)) {
        throw std::runtime_error("frame capture: a register-write record has an unknown register space");
    }
    record.offset = static_cast<std::uint32_t>(ValueOr(call, 1));
    record.value = static_cast<std::uint32_t>(ValueOr(call, 2));
    record.opcode = static_cast<std::uint32_t>(ValueOr(call, 3));
    record.index = static_cast<std::uint32_t>(ValueOr(call, 4));
    record.submitOrdinal = ValueOr(call, 5);
    record.flags = call.flags;
    return record;
}

FrameCommandBufferRecord DecodeCommandBuffer(const FrameCall& call) {
    if (call.kind != FrameCallKind::CommandBuffer || call.values.size() < 4) {
        throw std::runtime_error("frame capture: a command-buffer record is missing its payload");
    }
    FrameCommandBufferRecord record;
    record.submitOrdinal = ValueOr(call, 0);
    record.dwords = ValueOr(call, 1);
    record.registerCount = ValueOr(call, 2);
    record.flags = static_cast<std::uint32_t>(ValueOr(call, 3));
    return record;
}

FramePresentRecord DecodePresent(const FrameCall& call) {
    if (call.kind != FrameCallKind::Present || call.values.size() < 4) {
        throw std::runtime_error("frame capture: a present record is missing its payload");
    }
    FramePresentRecord record;
    record.address = call.address;
    record.pixelFormat = ValueOr(call, 0);
    record.width = static_cast<std::uint32_t>(ValueOr(call, 1));
    record.height = static_cast<std::uint32_t>(ValueOr(call, 2));
    record.tilingMode = static_cast<std::uint32_t>(ValueOr(call, 3));
    record.flags = static_cast<std::uint32_t>(ValueOr(call, 4));
    return record;
}

std::string FrameDeviceIdentity::PipelineCacheUuid() const {
    static constexpr char Hex[] = "0123456789abcdef";
    std::string text;
    text.reserve(pipelineCacheUuid.size() * 2);
    for (const auto byte : pipelineCacheUuid) {
        text += Hex[byte >> 4u];
        text += Hex[byte & 0x0fu];
    }
    return text;
}

FrameDeviceIdentity ParseFrameCaptureDeviceIdentity(std::string_view header) {
    FrameDeviceIdentity identity;
    const auto object = JsonObject(header, "device_identity");
    if (!object.empty()) {
        identity.available = true;
        if (const auto value = JsonNumber(object, "vendor_id")) identity.vendorId = static_cast<std::uint32_t>(*value);
        if (const auto value = JsonNumber(object, "device_id")) identity.deviceId = static_cast<std::uint32_t>(*value);
        if (const auto value = JsonNumber(object, "driver_version")) identity.driverVersion = static_cast<std::uint32_t>(*value);
        if (const auto value = JsonNumber(object, "driver_id")) identity.driverId = static_cast<std::uint32_t>(*value);
        if (const auto value = JsonNumber(object, "api_version")) identity.apiVersion = static_cast<std::uint32_t>(*value);
        if (const auto value = JsonNumber(object, "queue_family")) identity.queueFamily = static_cast<std::uint32_t>(*value);
        if (const auto value = JsonNumber(object, "device_type")) identity.deviceType = static_cast<std::uint32_t>(*value);
        if (const auto value = JsonNumber(object, "subgroup_size")) identity.subgroupSize = static_cast<std::uint32_t>(*value);
        if (const auto value = JsonNumber(object, "capabilities")) identity.capabilities = *value;
        identity.pipelineCacheUuid = ParseUuid(JsonString(object, "pipeline_cache_uuid"));
        identity.name = JsonString(object, "name");
        identity.driverName = JsonString(object, "driver_name");
        identity.driverInfo = JsonString(object, "driver_info");
        return identity;
    }
    // Backward-compatible fallback: old manifests may carry a human-readable
    // device string instead of the structured object.
    const auto name = JsonString(header, "device");
    if (!name.empty() && name != "unknown") {
        identity.available = true;
        identity.name = name;
    }
    return identity;
}

std::string FrameDeviceIdentityJson(const FrameDeviceIdentity& identity) {
    std::string out = "\"vendor_id\":" + std::to_string(identity.vendorId) +
        ",\"device_id\":" + std::to_string(identity.deviceId) +
        ",\"driver_version\":" + std::to_string(identity.driverVersion) +
        ",\"driver_id\":" + std::to_string(identity.driverId) +
        ",\"api_version\":" + std::to_string(identity.apiVersion) +
        ",\"queue_family\":" + std::to_string(identity.queueFamily) +
        ",\"device_type\":" + std::to_string(identity.deviceType) +
        ",\"subgroup_size\":" + std::to_string(identity.subgroupSize) +
        ",\"capabilities\":" + std::to_string(identity.capabilities) +
        ",\"pipeline_cache_uuid\":\"" + identity.PipelineCacheUuid() + "\"" +
        ",\"name\":\"" + EscapeJson(identity.name) + "\"" +
        ",\"driver_name\":\"" + EscapeJson(identity.driverName) + "\"" +
        ",\"driver_info\":\"" + EscapeJson(identity.driverInfo) + "\"";
    return out;
}

std::string FrameDeviceIdentityDisplayName(const FrameDeviceIdentity& identity) {
    if (!identity.name.empty()) return identity.name;
    if (identity.available && (identity.vendorId != 0 || identity.deviceId != 0)) {
        char text[64];
        std::snprintf(text, sizeof(text), "vulkan-%04x:%04x", identity.vendorId, identity.deviceId);
        return text;
    }
    return "unknown";
}

std::vector<FrameExpectedReference> ParseFrameCaptureExpectedReferences(std::string_view header) {
    std::vector<FrameExpectedReference> result;
    const auto expected = header.find("\"expected\"");
    if (expected == std::string_view::npos) return result;
    const auto refs = header.find("\"references\"", expected);
    if (refs == std::string_view::npos) return result;
    const auto open = header.find('[', refs);
    if (open == std::string_view::npos) return result;
    const auto close = header.find(']', open);
    if (close == std::string_view::npos) throw std::runtime_error("frame capture: expected.references is not terminated");
    const auto body = header.substr(open + 1, close - open - 1);
    for (std::size_t at = 0;;) {
        at = body.find('{', at);
        if (at == std::string_view::npos) break;
        const auto end = body.find('}', at);
        if (end == std::string_view::npos) throw std::runtime_error("frame capture: expected.references has an unterminated object");
        const auto object = body.substr(at, end - at + 1);
        const auto indexKey = object.find("\"index\"");
        const auto hashKey = object.find("\"hash\"");
        if (indexKey == std::string_view::npos || hashKey == std::string_view::npos) {
            throw std::runtime_error("frame capture: expected.references entry is missing index or hash");
        }
        const auto indexBegin = object.find_first_of("0123456789", indexKey);
        const auto hashBegin = object.find('"', object.find(':', hashKey));
        const auto hashEnd = hashBegin == std::string_view::npos ? hashBegin : object.find('"', hashBegin + 1);
        if (indexBegin == std::string_view::npos || hashBegin == std::string_view::npos || hashEnd == std::string_view::npos) {
            throw std::runtime_error("frame capture: expected.references entry is malformed");
        }
        FrameExpectedReference reference;
        const auto indexEnd = object.find_first_not_of("0123456789", indexBegin);
        const auto [parsedEnd, error] = std::from_chars(object.data() + indexBegin, object.data() + (indexEnd == std::string_view::npos ? object.size() : indexEnd), reference.index);
        if (error != std::errc{} || parsedEnd == object.data() + indexBegin) {
            throw std::runtime_error("frame capture: expected.references index is malformed");
        }
        const auto hex = object.substr(hashBegin + 1, hashEnd - hashBegin - 1);
        const auto [hashParsedEnd, hashError] = std::from_chars(hex.data(), hex.data() + hex.size(), reference.hash, 16);
        if (hashError != std::errc{} || hashParsedEnd != hex.data() + hex.size()) {
            throw std::runtime_error("frame capture: expected.references hash is malformed");
        }
        result.push_back(reference);
        at = end + 1;
    }
    return result;
}

FramePixelComparison CompareFramePixels(std::span<const std::byte> reference, std::span<const std::byte> candidate) {
    FramePixelComparison comparison;
    if (reference.size() != candidate.size() || reference.size() % 4 != 0) {
        comparison.maxChannelDifference = 255;
        return comparison;
    }
    const auto pixels = reference.size() / 4;
    for (std::size_t pixel = 0; pixel < pixels; ++pixel) {
        bool equal = true;
        for (std::size_t channel = 0; channel < 4; ++channel) {
            const auto difference = std::abs(static_cast<int>(reference[pixel * 4 + channel]) -
                                             static_cast<int>(candidate[pixel * 4 + channel]));
            comparison.maxChannelDifference = std::max(comparison.maxChannelDifference, difference);
            equal = equal && difference == 0;
        }
        ++comparison.comparedPixels;
        comparison.identicalPixels += equal ? 1u : 0u;
    }
    return comparison;
}

std::uint64_t FrameContentHash(std::span<const std::byte> bytes) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto byte : bytes) {
        hash ^= static_cast<std::uint64_t>(byte);
        hash *= 0x100000001b3ull;
    }
    return hash;
}

FrameCaptureWriter::FrameCaptureWriter(const std::filesystem::path& directory, int level) : directory(directory), level(level) {
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    requireCapture(!error && std::filesystem::is_directory(directory), "cannot create the directory " + directory.string());
    for (const auto name : {CallsName, MemoryName, HeaderName}) std::filesystem::remove(directory / name, error);
    calls.open(directory / CallsName, std::ios::binary | std::ios::trunc);
    memory.open(directory / MemoryName, std::ios::binary | std::ios::trunc);
    requireCapture(calls.is_open() && memory.is_open(), "cannot create the capture files in " + directory.string());
    calls.write(CallsMagic.data(), static_cast<std::streamsize>(CallsMagic.size()));
    memory.write(MemoryMagic.data(), static_cast<std::streamsize>(MemoryMagic.size()));
    requireCapture(calls.good() && memory.good(), "cannot write the capture files in " + directory.string());
}

void FrameCaptureWriter::WriteCall(const FrameCall& call) {
    FrameCallName(call.kind);
    const auto payload = encodeCall(call);
    requireCapture(payload.size() <= UINT32_MAX, "call record too large");
    std::lock_guard lock(mutex);
    requireCapture(!finished, "call written after the capture finished");
    const auto kind = static_cast<std::uint32_t>(call.kind);
    const auto bytes = static_cast<std::uint32_t>(payload.size());
    calls.write(reinterpret_cast<const char*>(&kind), sizeof(kind));
    calls.write(reinterpret_cast<const char*>(&bytes), sizeof(bytes));
    calls.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
    requireCapture(calls.good(), "cannot write " + (directory / CallsName).string());
}

void FrameCaptureWriter::WriteRange(std::uint64_t address, std::uint64_t bytes, FrameRangeKind kind, std::uint32_t protection, std::uint32_t access, std::uint64_t group) {
    requireCapture(kind != FrameRangeKind::Alias, "an alias range needs the address of the range it maps: use WriteAlias");
    FrameMemoryChunk chunk;
    chunk.kind = FrameMemoryKind::Range;
    chunk.rangeKind = kind;
    chunk.protection = protection;
    chunk.access = access;
    chunk.group = group;
    chunk.address = address;
    chunk.bytes = bytes;
    std::lock_guard lock(mutex);
    writeChunk(chunk, {});
}

void FrameCaptureWriter::WriteAlias(std::uint64_t address, std::uint64_t bytes, std::uint64_t target, std::uint32_t protection, std::uint32_t access) {
    FrameMemoryChunk chunk;
    chunk.kind = FrameMemoryKind::Range;
    chunk.rangeKind = FrameRangeKind::Alias;
    chunk.protection = protection;
    chunk.access = access;
    chunk.group = target;
    chunk.address = address;
    chunk.bytes = bytes;
    std::lock_guard lock(mutex);
    writeChunk(chunk, {});
}

void FrameCaptureWriter::Flush() {
    std::lock_guard lock(mutex);
    calls.flush();
    memory.flush();
}

std::uint64_t FrameCaptureWriter::WriteSnapshot(std::uint64_t group, std::uint64_t address, std::span<const std::byte> bytes) {    std::vector<Run> runs;
    for (std::size_t at = 0; at < bytes.size();) {
        const auto block = bytes.subspan(at, std::min(BlockBytes, bytes.size() - at));
        if (AllZero(block)) {
            at += block.size();
            continue;
        }
        if (!runs.empty() && runs.back().address + runs.back().bytes.size() == address + at && runs.back().bytes.size() + block.size() <= ChunkBytes) {
            runs.back().bytes = bytes.subspan(runs.back().address - address, runs.back().bytes.size() + block.size());
        } else {
            runs.push_back({address + at, block});
        }
        at += block.size();
    }
    const auto workers = std::max<std::size_t>(1, std::thread::hardware_concurrency() / 2);
    std::uint64_t stored = 0;
    for (std::size_t first = 0; first < runs.size(); first += workers) {
        const auto last = std::min(runs.size(), first + workers);
        std::vector<std::future<std::vector<std::byte>>> compressed;
        for (auto index = first; index < last; ++index) {
            compressed.push_back(std::async(std::launch::async, [this, run = runs[index]] { return compress(run.bytes); }));
        }
        std::lock_guard lock(mutex);
        for (auto index = first; index < last; ++index) {
            const auto payload = compressed[index - first].get();
            FrameMemoryChunk chunk;
            chunk.kind = FrameMemoryKind::Snapshot;
            chunk.group = group;
            chunk.address = runs[index].address;
            chunk.bytes = runs[index].bytes.size();
            chunk.compressedBytes = payload.size();
            writeChunk(chunk, payload);
            stored += chunk.bytes;
        }
    }
    return stored;
}

void FrameCaptureWriter::WriteDelta(std::uint64_t group, std::uint64_t completed, std::uint64_t address, std::span<const std::byte> bytes) {
    for (std::size_t at = 0; at < bytes.size(); at += ChunkBytes) {
        const auto part = bytes.subspan(at, std::min(ChunkBytes, bytes.size() - at));
        const auto payload = compress(part);
        FrameMemoryChunk chunk;
        chunk.kind = FrameMemoryKind::Delta;
        chunk.group = group;
        chunk.completed = completed;
        chunk.address = address + at;
        chunk.bytes = part.size();
        chunk.compressedBytes = payload.size();
        std::lock_guard lock(mutex);
        writeChunk(chunk, payload);
    }
}

void FrameCaptureWriter::WriteReference(std::uint64_t index, std::uint64_t address, std::span<const std::byte> pixels) {
    const auto payload = compress(pixels);
    FrameMemoryChunk chunk;
    chunk.kind = FrameMemoryKind::Reference;
    chunk.group = index;
    chunk.address = address;
    chunk.bytes = pixels.size();
    chunk.compressedBytes = payload.size();
    std::lock_guard lock(mutex);
    writeChunk(chunk, payload);
}

void FrameCaptureWriter::Finish(std::string_view header) {
    std::lock_guard lock(mutex);
    requireCapture(!finished, "capture finished twice");
    finished = true;
    calls.flush();
    memory.flush();
    requireCapture(calls.good() && memory.good(), "cannot flush the capture files in " + directory.string());
    calls.close();
    memory.close();
    std::ofstream file(directory / HeaderName, std::ios::binary | std::ios::trunc);
    file.write(header.data(), static_cast<std::streamsize>(header.size()));
    file.flush();
    requireCapture(file.good(), "cannot write " + (directory / HeaderName).string());
}

std::uint64_t FrameCaptureWriter::RawBytes() const {
    std::lock_guard lock(mutex);
    return rawBytes;
}

std::uint64_t FrameCaptureWriter::StoredBytes() const {
    std::lock_guard lock(mutex);
    return storedBytes;
}

const std::filesystem::path& FrameCaptureWriter::Directory() const {
    return directory;
}

void FrameCaptureWriter::writeChunk(const FrameMemoryChunk& chunk, std::span<const std::byte> payload) {
    requireCapture(!finished, "memory written after the capture finished");
    Encoder encoder;
    encoder.Put(static_cast<std::uint32_t>(chunk.kind));
    encoder.Put(static_cast<std::uint32_t>(chunk.rangeKind));
    encoder.Put(chunk.protection);
    encoder.Put(chunk.access);
    encoder.Put(chunk.group);
    encoder.Put(chunk.completed);
    encoder.Put(chunk.address);
    encoder.Put(chunk.bytes);
    encoder.Put(static_cast<std::uint64_t>(payload.size()));
    encoder.Put(std::uint64_t{0});
    memory.write(reinterpret_cast<const char*>(encoder.bytes.data()), static_cast<std::streamsize>(encoder.bytes.size()));
    memory.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
    requireCapture(memory.good(), "cannot write " + (directory / MemoryName).string());
    if (chunk.kind != FrameMemoryKind::Range) rawBytes += chunk.bytes;
    storedBytes += payload.size();
}

std::vector<std::byte> FrameCaptureWriter::compress(std::span<const std::byte> bytes) const {
    std::vector<std::byte> output(ZSTD_compressBound(bytes.size()));
    const auto written = ZSTD_compress(output.data(), output.size(), bytes.data(), bytes.size(), level);
    requireCapture(ZSTD_isError(written) == 0, std::string("zstd: ") + ZSTD_getErrorName(written));
    output.resize(written);
    return output;
}

struct FrameCaptureReader::Stream {
    std::ifstream file;
    ZSTD_DCtx* context = nullptr;
    std::vector<std::byte> compressed;

    ~Stream() {
        ZSTD_freeDCtx(context);
    }
};

FrameCaptureReader::FrameCaptureReader(const std::filesystem::path& directory) : memoryPath(directory / FrameCaptureWriter::MemoryName) {
    const auto callsPath = directory / FrameCaptureWriter::CallsName;
    const auto callBytes = readFile(callsPath);
    std::string_view callsMagic = FrameCaptureWriter::CallsMagic;
    if (hasMagic(callBytes, FrameCaptureWriter::CallsMagic)) {
        version = 4;
    } else if (hasMagic(callBytes, FrameCaptureWriter::CallsMagicV3)) {
        version = 3;
        callsMagic = FrameCaptureWriter::CallsMagicV3;
    } else if (hasMagic(callBytes, FrameCaptureWriter::CallsMagicV2)) {
        version = 2;
        callsMagic = FrameCaptureWriter::CallsMagicV2;
    } else if (hasMagic(callBytes, FrameCaptureWriter::CallsMagicV1)) {
        version = 1;
        callsMagic = FrameCaptureWriter::CallsMagicV1;
    } else {
        requireMagic(callBytes, FrameCaptureWriter::CallsMagic, callsPath);
    }
    std::size_t at = callsMagic.size();
    while (at < callBytes.size()) {
        if (callBytes.size() - at < 8) {
            truncated = true;
            break;
        }
        std::uint32_t kind = 0;
        std::uint32_t bytes = 0;
        std::memcpy(&kind, callBytes.data() + at, 4);
        std::memcpy(&bytes, callBytes.data() + at + 4, 4);
        requireCapture(knownCall(kind), callsPath.string() + ": unknown call kind " + std::to_string(kind) + " at byte " + std::to_string(at));
        if (callBytes.size() - at - 8 < bytes) {
            truncated = true;
            break;
        }
        calls.push_back(decodeCall(static_cast<FrameCallKind>(kind), std::span(callBytes).subspan(at + 8, bytes)));
        at += 8 + static_cast<std::size_t>(bytes);
    }

    std::ifstream memory(memoryPath, std::ios::binary);
    requireCapture(memory.is_open(), "cannot open " + memoryPath.string());
    memory.seekg(0, std::ios::end);
    const auto size = static_cast<std::uint64_t>(memory.tellg());
    std::string magic(FrameCaptureWriter::MemoryMagic.size(), '\0');
    memory.seekg(0);
    memory.read(magic.data(), static_cast<std::streamsize>(magic.size()));
    requireCapture(memory.good() && magic == FrameCaptureWriter::MemoryMagic, memoryPath.string() + " is not a frame capture file");
    std::uint64_t offset = magic.size();
    while (offset < size) {
        if (size - offset < ChunkHeaderBytes) {
            truncated = true;
            break;
        }
        std::array<std::byte, ChunkHeaderBytes> raw{};
        memory.seekg(static_cast<std::streamoff>(offset));
        memory.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
        requireCapture(memory.good(), "cannot read " + memoryPath.string());
        Decoder decoder(raw);
        FrameMemoryChunk chunk;
        const auto kind = decoder.Take<std::uint32_t>("memory kind");
        const auto rangeKind = decoder.Take<std::uint32_t>("range kind");
        requireCapture(kind >= 1 && kind <= 4 && rangeKind >= 1 && rangeKind <= 6, memoryPath.string() + ": corrupt chunk header at byte " + std::to_string(offset));
        chunk.kind = static_cast<FrameMemoryKind>(kind);
        chunk.rangeKind = static_cast<FrameRangeKind>(rangeKind);
        chunk.protection = decoder.Take<std::uint32_t>("protection");
        chunk.access = decoder.Take<std::uint32_t>("access");
        chunk.group = decoder.Take<std::uint64_t>("group");
        chunk.completed = decoder.Take<std::uint64_t>("completed serial");
        chunk.address = decoder.Take<std::uint64_t>("address");
        chunk.bytes = decoder.Take<std::uint64_t>("bytes");
        chunk.compressedBytes = decoder.Take<std::uint64_t>("compressed bytes");
        requireCapture((chunk.kind == FrameMemoryKind::Range) == (chunk.compressedBytes == 0), memoryPath.string() + ": chunk payload does not match its kind at byte " + std::to_string(offset));
        chunk.offset = offset + ChunkHeaderBytes;
        if (size - chunk.offset < chunk.compressedBytes) {
            truncated = true;
            break;
        }
        chunks.push_back(chunk);
        offset = chunk.offset + chunk.compressedBytes;
    }

    const auto headerPath = directory / FrameCaptureWriter::HeaderName;
    if (std::filesystem::exists(headerPath)) {
        const auto bytes = readFile(headerPath);
        header.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    } else {
        truncated = true;
    }
}

const std::vector<FrameCall>& FrameCaptureReader::Calls() const {
    return calls;
}

const std::vector<FrameMemoryChunk>& FrameCaptureReader::Chunks() const {
    return chunks;
}

const std::string& FrameCaptureReader::Header() const {
    return header;
}

std::uint32_t FrameCaptureReader::Version() const {
    return version;
}

bool FrameCaptureReader::Truncated() const {
    return truncated;
}

void FrameCaptureReader::Read(const FrameMemoryChunk& chunk, std::span<std::byte> destination) const {
    requireCapture(chunk.kind != FrameMemoryKind::Range, "a range chunk has no bytes");
    requireCapture(destination.size() == chunk.bytes, "destination size does not match the chunk");
    auto stream = takeStream();
    const auto compressedBytes = static_cast<std::size_t>(chunk.compressedBytes);
    if (stream->compressed.size() < compressedBytes) stream->compressed.resize(compressedBytes);
    stream->file.clear();
    stream->file.seekg(static_cast<std::streamoff>(chunk.offset));
    stream->file.read(reinterpret_cast<char*>(stream->compressed.data()), static_cast<std::streamsize>(compressedBytes));
    if (!stream->file.good()) throw std::runtime_error("frame capture: cannot read " + memoryPath.string());
    const auto written = ZSTD_decompressDCtx(stream->context, destination.data(), destination.size(), stream->compressed.data(), compressedBytes);
    if (ZSTD_isError(written) != 0) throw std::runtime_error(std::string("frame capture: zstd: ") + ZSTD_getErrorName(written));
    if (written != chunk.bytes) throw std::runtime_error("frame capture: chunk at " + std::to_string(chunk.address) + " decompressed to the wrong size");
    returnStream(std::move(stream));
}

std::vector<std::byte> FrameCaptureReader::Read(const FrameMemoryChunk& chunk) const {
    std::vector<std::byte> bytes(chunk.bytes);
    Read(chunk, bytes);
    return bytes;
}

FrameCaptureReader::~FrameCaptureReader() = default;

std::unique_ptr<FrameCaptureReader::Stream> FrameCaptureReader::takeStream() const {
    {
        const std::lock_guard lock(streamMutex);
        if (!streams.empty()) {
            auto stream = std::move(streams.back());
            streams.pop_back();
            return stream;
        }
    }
    auto stream = std::make_unique<Stream>();
    stream->file.open(memoryPath, std::ios::binary);
    if (!stream->file.is_open()) throw std::runtime_error("frame capture: cannot open " + memoryPath.string());
    stream->context = ZSTD_createDCtx();
    if (stream->context == nullptr) throw std::runtime_error("frame capture: zstd: cannot create a decompression context");
    return stream;
}

void FrameCaptureReader::returnStream(std::unique_ptr<Stream> stream) const {
    const std::lock_guard lock(streamMutex);
    streams.push_back(std::move(stream));
}

}
