#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMECAPTURE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMECAPTURE_HPP

#include "SceShaders.hpp"
#include <array>
#include <compare>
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
    // Phase 8 targeted-capture records. They stay inside the existing
    // calls.bin/memory.bin format and only add kinds; replay treats them as
    // observation-only records.
    RangeAccess = 22,
    RegisterWrite = 23,
    CommandBuffer = 24,
    Present = 25,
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

// --- Phase 8 targeted capture ---------------------------------------------
//
// A targeted capture can watch guest ranges that no GuestAllocations entry
// covers (APS5_FRAME_CAPTURE_RANGES). Producer/consumer records correlate one
// shader reference with those watched ranges so the front-end loading pass can
// be attributed without guessing from raw memory deltas.
struct FrameCaptureRange {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;

    auto operator<=>(const FrameCaptureRange&) const = default;
};

// Parses "address+size;address+size;..." in hexadecimal (0x-prefixed) or
// decimal. Empty/whitespace-only input returns an empty vector. Zero-sized,
// overflowing or malformed entries throw std::runtime_error.
std::vector<FrameCaptureRange> ParseFrameCaptureRanges(std::string_view text);
std::optional<FrameCaptureRange> IntersectFrameCaptureRange(const FrameCaptureRange& first, const FrameCaptureRange& second);
// Every overlap between [address, address+bytes) and the watched ranges, in
// watched-range order. Adjacent/overlapping watched ranges are merged first.
std::vector<FrameCaptureRange> WatchedFrameCaptureOverlaps(std::uint64_t address, std::uint64_t bytes,
                                                           std::span<const FrameCaptureRange> watched);
// Adds the parts of `watched` not already covered by `covered` to `result`.
void AppendUncoveredFrameCaptureRanges(std::span<const FrameCaptureRange> watched,
                                       std::span<const FrameCaptureRange> covered,
                                       std::vector<FrameCaptureRange>& result);

enum class FrameRangeDirection : std::uint32_t {
    Unknown = 0,
    Producer = 1,
    Consumer = 2,
    ReadWrite = 3,
};

struct FrameRangeAccessFlags {
    static constexpr std::uint32_t Supplied = 1u << 0u;   // direction came from the hook
    static constexpr std::uint32_t Inferred = 1u << 1u;   // recorder inferred a default
    static constexpr std::uint32_t Watched = 1u << 2u;    // intersects a watched range
    static constexpr std::uint32_t Descriptor = 1u << 3u; // descriptor kind/index are valid
    static constexpr std::uint32_t Image = 1u << 4u;      // descriptor is an image
    static constexpr std::uint32_t Buffer = 1u << 5u;     // descriptor is a buffer
    static constexpr std::uint32_t ObservedWrite = 1u << 6u; // memory changed after the access
    static constexpr std::uint32_t ObservedRead = 1u << 7u;  // no change in the next interval
};

// RangeAccess (call kind 22) payload. values[] layout:
//   0 shaderHash, 1 moduleId, 2 operation, 3 stage, 4 descriptorKind,
//   5 descriptorIndex, 6 address, 7 bytes, 8 direction, 9 flags,
//   10 shaderOrdinal. address/size/flags are mirrored on the FrameCall.
struct FrameRangeAccessRecord {
    std::uint64_t shaderHash = 0;
    std::uint64_t moduleId = 0;
    std::uint32_t operation = 0;
    std::uint32_t stage = 0;
    std::uint32_t descriptorKind = 0;
    std::uint32_t descriptorIndex = 0;
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    FrameRangeDirection direction = FrameRangeDirection::Unknown;
    std::uint32_t flags = 0;
    std::uint64_t shaderOrdinal = 0;

    [[nodiscard]] bool Producer() const {
        return direction == FrameRangeDirection::Producer || direction == FrameRangeDirection::ReadWrite;
    }
    [[nodiscard]] bool Consumer() const {
        return direction == FrameRangeDirection::Consumer || direction == FrameRangeDirection::ReadWrite;
    }
};
FrameRangeAccessRecord DecodeRangeAccess(const FrameCall& call);

enum class FrameRegisterSpace : std::uint32_t {
    Context = 0,
    Uconfig = 1,
    Shader = 2,
    Config = 3,
    Queue = 4,
};

// AMD FSR registers carried by the front-end loading command buffer.
struct FrameRegisterOffsets {
    static constexpr std::uint32_t PaScFsrEnable = 0xF0;
    static constexpr std::uint32_t FsrRecursions0 = 0xF1;
    static constexpr std::uint32_t FsrRecursions1 = 0xF2;
    static constexpr std::uint32_t FsrWindowLeft = 0x2BC;
    static constexpr std::uint32_t FsrWindowRight = 0x2BD;
    static constexpr std::uint32_t FsrControlPointsLeftX = 0x2C4;
    static constexpr std::uint32_t FsrControlPointsLeftY = 0x2CC;
    static constexpr std::uint32_t FsrAlphaLeftX = 0x2E4;
    static constexpr std::uint32_t FsrAlphaLeftY = 0x2E8;
};
[[nodiscard]] bool FrameRegisterIsFsr(FrameRegisterSpace space, std::uint32_t offset);
[[nodiscard]] bool FrameRegisterIsFsrWindow(FrameRegisterSpace space, std::uint32_t offset);

struct FrameRegisterWriteFlags {
    static constexpr std::uint32_t Fsr = 1u << 0u;
    static constexpr std::uint32_t FsrWindow = 1u << 1u;
    static constexpr std::uint32_t OutOfBand = 1u << 2u;
    static constexpr std::uint32_t Targeted = 1u << 3u;
    static constexpr std::uint32_t Indirect = 1u << 4u;
};

// RegisterWrite (call kind 23) payload. values[] layout:
//   0 space, 1 offset, 2 value, 3 packet opcode, 4 index in packet,
//   5 submitOrdinal. address/size mirror the command buffer; queue is the
//   submission queue; flags carry FrameRegisterWriteFlags.
struct FrameRegisterWriteRecord {
    FrameRegisterSpace space = FrameRegisterSpace::Context;
    std::uint32_t offset = 0;
    std::uint32_t value = 0;
    std::uint32_t opcode = 0;
    std::uint32_t index = 0;
    std::uint64_t submitOrdinal = 0;
    std::uint32_t flags = 0;

    [[nodiscard]] bool Fsr() const { return (flags & FrameRegisterWriteFlags::Fsr) != 0; }
    [[nodiscard]] bool FsrWindow() const { return (flags & FrameRegisterWriteFlags::FsrWindow) != 0; }
    [[nodiscard]] bool OutOfBand() const { return (flags & FrameRegisterWriteFlags::OutOfBand) != 0; }
};
FrameRegisterWriteRecord DecodeRegisterWrite(const FrameCall& call);

struct FrameCommandBufferFlags {
    static constexpr std::uint32_t OutOfBand = 1u << 0u;
    static constexpr std::uint32_t Targeted = 1u << 1u;
    static constexpr std::uint32_t RegisterWrites = 1u << 2u;
    static constexpr std::uint32_t Truncated = 1u << 3u;
    static constexpr std::uint32_t Unreadable = 1u << 4u;
};

// CommandBuffer (call kind 24) payload. values[] layout:
//   0 submitOrdinal, 1 dwords, 2 registerCount, 3 flags. address/size/queue
//   mirror the recorded Submit call.
struct FrameCommandBufferRecord {
    std::uint64_t submitOrdinal = 0;
    std::uint64_t dwords = 0;
    std::uint64_t registerCount = 0;
    std::uint32_t flags = 0;
};
FrameCommandBufferRecord DecodeCommandBuffer(const FrameCall& call);

struct FramePresentFlags {
    static constexpr std::uint32_t OutOfBand = 1u << 0u;
    static constexpr std::uint32_t Trigger = 1u << 1u;
};

// Present (call kind 25) payload. values[] layout:
//   0 pixelFormat, 1 width, 2 height, 3 tilingMode, 4 flags.
// address mirrors the displayed guest buffer.
struct FramePresentRecord {
    std::uint64_t address = 0;
    std::uint64_t pixelFormat = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t tilingMode = 0;
    std::uint32_t flags = 0;

    [[nodiscard]] bool OutOfBand() const { return (flags & FramePresentFlags::OutOfBand) != 0; }
};
FramePresentRecord DecodePresent(const FrameCall& call);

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
    void WriteRange(std::uint64_t address, std::uint64_t bytes, FrameRangeKind kind,
                    std::uint32_t protection, std::uint32_t access, std::uint64_t group = 0);
    void WriteAlias(std::uint64_t address, std::uint64_t bytes, std::uint64_t target, std::uint32_t protection, std::uint32_t access);
    std::uint64_t WriteSnapshot(std::uint64_t group, std::uint64_t address, std::span<const std::byte> bytes);
    // Push buffered calls/memory to disk so a later abnormal title exit does
    // not discard an already-taken targeted snapshot.
    void Flush();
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
