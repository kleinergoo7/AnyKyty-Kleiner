#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMECAPTURE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMECAPTURE_HPP

#include "SceShaders.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace AgcDriver {

enum class FrameCallKind : std::uint32_t {
    RegisterShader = 1,
    ResolveShaderAbi = 2,
    ResolveGraphicsAbi = 3,
    ResolveGraphicsStagesAbi = 4,
    RegisterVideoOutput = 5,
    SetTessellationFactorRing = 6,
    Submit = 7,
    Flip = 8,
    ReserveEopFlip = 9,
    Suspend = 10,
    Memory = 11,
    FrameStart = 12,
    End = 13,
    DisplayBuffer = 14,
    UnregisterVideoOutput = 15,
    // v3/v4: deterministic shader replay state. The payload stays in the
    // existing values/context/primitive channels so the v1/v2 call decoder is
    // unchanged; the ShaderCapture indirect fields require calls format 4.
    PipelineKey = 16,
    DescriptorState = 17,
    ResourceState = 18,
    SparseBind = 19,
    SyncState = 20,
    ShaderCapture = 21,
};

struct FrameCall {
    FrameCallKind kind = FrameCallKind::End;
    std::uint64_t ordinal = 0;
    std::uint64_t timeNs = 0;
    std::uint64_t thread = 0;
    std::uint64_t accepted = 0;
    std::uint64_t completed = 0;
    std::uint32_t queue = 0;
    std::uint32_t flags = 0;
    bool cpuFlip = false;
    std::uint64_t address = 0;
    std::uint64_t size = 0;
    std::vector<std::uint64_t> values;
    std::vector<ShaderRegister> context;
    std::vector<ShaderRegister> primitive;
};

enum class FrameMemoryKind : std::uint32_t { Range = 1, Snapshot, Delta, Reference };

enum class FrameRangeKind : std::uint32_t { Watched = 1, Unwatched, Section, Alias, File, Host };

struct FrameRangeAccess {
    static constexpr std::uint32_t Readable = 1;
    static constexpr std::uint32_t Writable = 2;
    static constexpr std::uint32_t Gpu = 4;
};

struct FrameMemoryChunk {
    FrameMemoryKind kind = FrameMemoryKind::Range;
    FrameRangeKind rangeKind = FrameRangeKind::Watched;
    std::uint32_t protection = 0;
    std::uint32_t access = 0;
    std::uint64_t group = 0;
    std::uint64_t completed = 0;
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::uint64_t compressedBytes = 0;
    std::uint64_t offset = 0;
};

// --- v3/v4 extension records ----------------------------------------------
//
// These records use only the existing FrameCall fields
// (address/size/queue/flags/values/context), so the v1/v2 call decoder stays
// unchanged. ShaderCapture gained indirect fields at values[26..28] in calls
// format 4; a v3 reader must not interpret those indices as indirect data.

enum class FrameSparseResourceKind : std::uint64_t {
    GuestRange = 0,
    Buffer = 1,
    Image = 2,
};

struct FrameSparseBindFlags {
    static constexpr std::uint64_t Bind = 1u << 0u;             // 1 bind, 0 unbind
    static constexpr std::uint64_t RendererObserved = 1u << 1u; // renderer called the hook
    static constexpr std::uint64_t RemapBoundary = 1u << 2u;    // guest mapping changed here
    static constexpr std::uint64_t GuestRange = 1u << 3u;       // identity is a guest address range
    static constexpr std::uint64_t VirtualPages = 1u << 4u;     // virtualPages is meaningful
};

// Payload of a SparseBind (call kind 19) record. values[] layout:
//   0 resourceKind, 1 resourceId, 2 address, 3 bytes, 4 pageSize,
//   5 bindingId, 6 offset, 7 virtualPages, 8 queueFamily, 9 flags,
//   10 supersededGroup (remap marker only, optional).
// address/size/queue/flags are mirrored on the FrameCall for the existing
// diff/filter/describe paths.
//
// Records emitted by the guest-mirror binder set RendererObserved and carry the
// mirror command cookie as resourceId/bindingId plus the byte offset of the run
// within the mirror. Records synthesized by the recorder (initial bind and
// remap boundaries) leave RendererObserved clear and use queueFamily 0.
struct FrameSparseBindRecord {
    FrameSparseResourceKind resourceKind = FrameSparseResourceKind::GuestRange;
    std::uint64_t resourceId = 0;
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::uint64_t pageSize = 0;
    std::uint64_t bindingId = 0;
    std::uint64_t offset = 0;
    std::uint64_t virtualPages = 0;
    std::uint64_t supersededGroup = 0;
    std::uint32_t queueFamily = 0;
    std::uint32_t flags = 0;

    [[nodiscard]] bool Bind() const { return (flags & FrameSparseBindFlags::Bind) != 0; }
    [[nodiscard]] bool RendererObserved() const { return (flags & FrameSparseBindFlags::RendererObserved) != 0; }
    [[nodiscard]] bool Remap() const { return (flags & FrameSparseBindFlags::RemapBoundary) != 0; }
    [[nodiscard]] bool Guest() const { return (flags & FrameSparseBindFlags::GuestRange) != 0; }
};
FrameSparseBindRecord DecodeSparseBind(const FrameCall& call);

struct FrameMemoryFlags {
    static constexpr std::uint32_t RemapSnapshot = 1u << 0u; // Memory call wrote a fresh snapshot
    static constexpr std::uint32_t Superseded = 1u << 1u;    // deltas before a remap boundary
};
struct FrameMemoryRecord {
    std::uint64_t group = 0;
    std::uint64_t completed = 0;
    std::uint32_t flags = 0; // FrameMemoryFlags, stored on FrameCall::flags
};
FrameMemoryRecord DecodeMemoryCall(const FrameCall& call);

struct FrameIndirectFlags {
    static constexpr std::uint32_t SourceAddress = 1u << 0u;   // source address recorded
    static constexpr std::uint32_t SourceBytesDerived = 1u << 1u; // source length derived from the operation
    static constexpr std::uint32_t CapturedBytes = 1u << 2u;   // raw argument words copied here
    static constexpr std::uint32_t ResolvedShape = 1u << 3u;   // groups/threads are the resolved launch
    static constexpr std::uint32_t BytesInMemory = 1u << 4u;   // argument bytes are in memory.bin at the source range
};
struct FrameIndirectArguments {
    std::uint64_t sourceAddress = 0;
    std::uint64_t sourceBytes = 0;
    std::array<std::uint32_t, 5> words{};
    std::uint32_t wordCount = 0;
    std::uint32_t flags = 0;
    std::array<std::uint32_t, 3> groups{};
    std::array<std::uint32_t, 3> threads{};
    std::array<std::uint32_t, 3> dispatchThreads{};

    [[nodiscard]] bool Recorded() const { return sourceAddress != 0 || wordCount != 0; }
};
// ShaderCapture index 26 = source bytes, 27 = captured word count,
// 28 = indirect flags, then the captured words precede the user-data and
// flattened-SRT words.
FrameIndirectArguments DecodeShaderCaptureIndirect(const FrameCall& call, std::uint32_t callsVersion = 4);

// Vulkan device identity recorded in capture.json. Older manifests have only
// "device":"unknown"; ParseFrameCaptureDeviceIdentity reports unavailable for
// them so v1/v2/v3 captures stay readable.
struct FrameDeviceIdentity {
    bool available = false;
    std::uint32_t vendorId = 0;
    std::uint32_t deviceId = 0;
    std::uint32_t driverVersion = 0;
    std::uint32_t driverId = 0;
    std::uint32_t apiVersion = 0;
    std::uint32_t queueFamily = 0;
    std::uint32_t deviceType = 0;
    std::uint32_t subgroupSize = 0;
    std::uint64_t capabilities = 0;
    std::array<std::uint8_t, 16> pipelineCacheUuid{};
    std::string name;
    std::string driverName;
    std::string driverInfo;

    [[nodiscard]] std::string PipelineCacheUuid() const;
};
FrameDeviceIdentity ParseFrameCaptureDeviceIdentity(std::string_view header);
// Returns the body of the "device_identity" manifest object (without braces).
std::string FrameDeviceIdentityJson(const FrameDeviceIdentity& identity);
std::string FrameDeviceIdentityDisplayName(const FrameDeviceIdentity& identity);

struct FrameExpectedReference {
    std::uint64_t index = 0;
    std::uint64_t hash = 0;
};
// Parses expected.references from capture.json. Returns an empty vector when the
// manifest has no expected references (older captures).
std::vector<FrameExpectedReference> ParseFrameCaptureExpectedReferences(std::string_view header);

struct FramePixelComparison {
    std::uint64_t comparedPixels = 0;
    std::uint64_t identicalPixels = 0;
    int maxChannelDifference = 0;

    [[nodiscard]] bool Identical() const {
        return comparedPixels != 0 && comparedPixels == identicalPixels && maxChannelDifference == 0;
    }
};
FramePixelComparison CompareFramePixels(std::span<const std::byte> reference, std::span<const std::byte> candidate);
// Byte-wise FNV-1a. Used for manifest/replay reference-output hashes so the
// recorder and replay tool agree on the same value.
std::uint64_t FrameContentHash(std::span<const std::byte> bytes);

class FrameCaptureWriter {
public:
    static constexpr std::string_view CallsName = "calls.bin";
    static constexpr std::string_view MemoryName = "memory.bin";
    static constexpr std::string_view HeaderName = "capture.json";
    static constexpr std::string_view CallsMagic = "aps5-frame-calls 4\n";
    static constexpr std::string_view CallsMagicV3 = "aps5-frame-calls 3\n";
    static constexpr std::string_view CallsMagicV2 = "aps5-frame-calls 2\n";
    static constexpr std::string_view CallsMagicV1 = "aps5-frame-calls 1\n";
    static constexpr std::string_view MemoryMagic = "aps5-frame-memory 1\n";
    static constexpr std::size_t BlockBytes = 64u * 1024u;
    static constexpr std::size_t ChunkBytes = 4u * 1024u * 1024u;

    explicit FrameCaptureWriter(const std::filesystem::path& directory, int level = 1);
    FrameCaptureWriter(const FrameCaptureWriter&) = delete;
    FrameCaptureWriter& operator=(const FrameCaptureWriter&) = delete;

    void WriteCall(const FrameCall& call);
    void WriteRange(std::uint64_t address, std::uint64_t bytes, FrameRangeKind kind, std::uint32_t protection, std::uint32_t access);
    void WriteAlias(std::uint64_t address, std::uint64_t bytes, std::uint64_t target, std::uint32_t protection, std::uint32_t access);
    std::uint64_t WriteSnapshot(std::uint64_t group, std::uint64_t address, std::span<const std::byte> bytes);
    // Compatibility overload for callers that do not track snapshot groups.
    std::uint64_t WriteSnapshot(std::uint64_t address, std::span<const std::byte> bytes) {
        return WriteSnapshot(0, address, bytes);
    }
    void WriteDelta(std::uint64_t group, std::uint64_t completed, std::uint64_t address, std::span<const std::byte> bytes);
    void WriteReference(std::uint64_t index, std::uint64_t address, std::span<const std::byte> pixels);
    void Finish(std::string_view header);

    std::uint64_t RawBytes() const;
    std::uint64_t StoredBytes() const;
    const std::filesystem::path& Directory() const;

private:
    void writeChunk(const FrameMemoryChunk& chunk, std::span<const std::byte> payload);
    std::vector<std::byte> compress(std::span<const std::byte> bytes) const;

    std::filesystem::path directory;
    int level;
    mutable std::mutex mutex;
    std::ofstream calls;
    std::ofstream memory;
    std::uint64_t rawBytes = 0;
    std::uint64_t storedBytes = 0;
    bool finished = false;
};

class FrameCaptureReader {
public:
    explicit FrameCaptureReader(const std::filesystem::path& directory);
    ~FrameCaptureReader();

    const std::vector<FrameCall>& Calls() const;
    const std::vector<FrameMemoryChunk>& Chunks() const;
    const std::string& Header() const;
    std::uint32_t Version() const;
    bool Truncated() const;
    void Read(const FrameMemoryChunk& chunk, std::span<std::byte> destination) const;
    std::vector<std::byte> Read(const FrameMemoryChunk& chunk) const;

private:
    struct Stream;

    std::unique_ptr<Stream> takeStream() const;
    void returnStream(std::unique_ptr<Stream> stream) const;

    std::filesystem::path memoryPath;
    mutable std::mutex streamMutex;
    mutable std::vector<std::unique_ptr<Stream>> streams;
    std::vector<FrameCall> calls;
    std::vector<FrameMemoryChunk> chunks;
    std::string header;
    std::uint32_t version = 2;
    bool truncated = false;
};

std::string_view FrameCallName(FrameCallKind kind);
bool AllZero(std::span<const std::byte> bytes);
using GuestRead = void (*)(std::uint64_t address, std::span<std::byte> destination);
std::uint64_t ReadAroundRanges(std::uint64_t address, std::span<std::byte> bytes, std::span<const std::pair<std::uint64_t, std::uint64_t>> skipped, GuestRead read);

}

#endif
