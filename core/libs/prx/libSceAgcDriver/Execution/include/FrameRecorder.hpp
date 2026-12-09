#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMERECORDER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMERECORDER_HPP

#include "prx/libSceAgcDriver/Execution/include/FrameCapture.hpp"
#include "prx/libSceAgcDriver/Execution/include/FrameCaptureHook.hpp"
#include "prx/libSceAgcDriver/Execution/include/FrameCaptureTrigger.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include "SceTypes.hpp"
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <vector>

namespace AgcDriver {

bool ReadFrameCaptureMemory(std::uint64_t address, std::span<std::byte> destination);
// Renderer-owned GPU-thread copy/poll path used by snapshot/sampler captures.
// Returns true when at least part of the range was captured; `captured` is the
// real byte count (a watched range may extend past an image footprint).
bool ReadFrameCaptureMemoryGpu(std::uint64_t address, std::span<std::byte> destination,
                               std::size_t* captured);
// Snapshot mode reads the host backing of a watched range. A renderer readback
// (SendCommandSync) is illegal while the command-processor thread is live, so
// this suppresses it; unwritten GPU bytes stay visibly unreadable rather than
// aborting the capture.
void SetFrameCaptureBackingOnly(bool enabled);
bool IsFrameCaptureDriverMemory(std::uint64_t address, std::uint64_t bytes);
std::vector<std::uint32_t> FrameCapturePendingEopTokens();
void StartFrameCaptureSerials();
void StopFrameCaptureSerials() noexcept;

class FrameRecorder {
public:
    static FrameRecorder* Active();

    void RegisterShader(const Shader* shader, const std::function<void()>& accept = {});
    void ResolveShaderAbi(const Shader* shader, std::span<const ShaderRegister> context, std::span<const ShaderRegister> primitive);
    void ResolveGraphicsStagesAbi(std::span<const Shader* const> stages, std::span<const ShaderRegister> context, std::span<const ShaderRegister> primitive);
    void ResolveGraphicsAbi(const Shader* vertex, const Shader* pixel, std::uint32_t primitiveType);
    void RegisterVideoOutput(std::uint32_t handle, const std::function<void()>& accept = {});
    void UnregisterVideoOutput(std::uint32_t handle, const std::function<void()>& accept = {});
    void SetTessellationFactorRing(std::uint64_t address, std::uint32_t size, const std::function<void()>& accept);
    void Submit(const Packet& packet, std::uint32_t queue, const std::function<bool()>& accept);
    void Flip(const FlipInfo& info, const std::function<void()>& accept);
    std::uint32_t ReserveEopFlip(const FlipInfo& info, const std::function<std::uint32_t()>& reserve);
    void Suspend(const std::function<void()>& accept);
    void PresentBuffer(const DisplayBuffer& buffer);
    void HostCapture(const FrameCaptureHook::OperationState& state);
    void SparseBind(const FrameCaptureHook::SparseBindState& state);

private:
    enum class State { Waiting, Recording, Done };
    enum class RegisterCaptureMode { Off, Targeted, All };

    struct Range {
        std::uint64_t address;
        std::uint64_t bytes;
        FrameRangeKind kind;
        std::uint32_t protection;
        std::uint32_t access;
        std::vector<std::uint64_t> hashes;
    };

    struct Reference {
        std::uint64_t index;
        std::uint64_t address;
        std::uint32_t width;
        std::uint32_t height;
        std::uint64_t bytes;
        std::uint64_t hash;
    };

    FrameRecorder(std::filesystem::path directory, std::filesystem::path trigger, FrameCaptureTriggerConfig triggerConfig,
                  std::vector<FrameCaptureRange> watchedRanges, std::uint64_t durationMs, RegisterCaptureMode registerMode,
                  bool snapshotMemory, bool onlyWatched, std::uint64_t snapshotIntervalMs,
                  std::uint64_t sampleIntervalMs);
    FrameCall make(FrameCallKind kind) const;
    std::uint64_t write(FrameCall call);
    std::uint64_t record(FrameCall call, const std::function<void()>& accept = {});
    void reserveEopFlipLocked(const FlipInfo& info, std::uint32_t token);
    void handOff(FrameCall call, const std::function<bool()>& accept);
    bool shouldStartLocked(FrameCaptureStartEvent event);
    void maybeStartAtEvent(FrameCaptureStartEvent event);
    void maybeStopAtDurationLocked();
    void frameBoundaryLocked();
    void start();
    void finish();
    void emitMemory(bool snapshot);
    void snapshotRanges(std::uint64_t group);
    void handleGuestRemap();
    void writeSparseBind(const FrameCaptureHook::SparseBindState& state, std::uint64_t supersededGroup = 0);
    void flushSparseLocked();
    void emitRangeAccess(const FrameCaptureHook::OperationState& state, std::uint64_t shaderOrdinal);
    void resolvePendingRangeAccess(std::span<const std::pair<std::uint64_t, std::uint64_t>> changed);
    void writeCommandBufferRecords(const FrameCall& submit);
    static std::uint64_t Fingerprint(const std::vector<Range>& ranges);
    bool MappingsChanged();
    void collectRanges(std::vector<Range>& target);
    bool covers(std::uint64_t address, std::uint64_t bytes) const;
    bool watched(std::uint64_t address, std::uint64_t bytes) const;
    void checkDisk() const;
    void stop(const char* reason) noexcept;
    static void HostCaptureThunk(const FrameCaptureHook::OperationState& state);
    static void SparseBindThunk(const FrameCaptureHook::SparseBindState& state);

    const std::filesystem::path directory;
    const std::filesystem::path trigger;
    FrameCaptureTriggerConfig triggerConfig;
    const std::vector<FrameCaptureRange> watchedRanges;
    const std::uint64_t durationMs;
    const RegisterCaptureMode registerMode;
    // Snapshot mode writes full range snapshots at the start and end and does
    // not require a GPU-idle settle per submission. Use it for long targeted
    // captures where the title never idles; the decoder still sees real bytes
    // and marks any unreadable byte explicitly.
    const bool snapshotMemory;
    // Target-only mode stores just the watched ranges, not every guest
    // allocation. Use it for long captures where a full guest snapshot would
    // be hundreds of megabytes per snapshot.
    const bool onlyWatched;
    // Periodic durable snapshots while recording (0 disables).
    const std::uint64_t snapshotIntervalMs;
    std::uint64_t       nextSnapshotMs = 0;
    // Out-of-band sampler: snapshots watched ranges on a timer without
    // intercepting submits or installing a render sink.
    const bool          samplerOnly;
    const std::uint64_t sampleIntervalMs;
    const std::chrono::steady_clock::time_point origin;
    std::uint64_t frames;
    std::mutex mutex;
    State state = State::Waiting;
    std::atomic<bool> done{false};
    std::unique_ptr<FrameCaptureWriter> writer;
    std::vector<FrameCall> prologue;
    bool writingPrologue = false;
    std::optional<FrameCall> initialTessellationRing;
    std::map<std::uint32_t, FrameCall> reservations;
    std::vector<Range> ranges;
    std::mutex displayMutex;
    std::map<std::uint64_t, DisplayBuffer> displayBuffers;
    bool collectDisplay = false;
    std::uint64_t boundaries = 0;
    std::uint64_t recordedFrames = 0;
    std::uint64_t startBoundary = 0;
    std::uint64_t attempts = 0;
    std::atomic<std::uint64_t> ordinal{0};
    std::mutex hostMutex;
    std::atomic<bool> hostCapture{false};
    std::uint64_t memoryGroups = 0;
    std::uint64_t unreadableBytes = 0;
    bool          memoryStale = false;
    std::uint64_t allocationGeneration = 0;
    std::uint64_t unrecordedAccepts = 0;
    std::uint64_t remaps = 0;
    std::vector<Reference> references;
    FrameCaptureHook::DeviceIdentity deviceIdentity;
    FrameCaptureStartReason startReason = FrameCaptureStartReason::None;
    std::uint64_t startedAtMs = 0;
    bool stoppedAtDuration = false;
    struct PendingRangeAccess {
        FrameCall call;
    };
    std::vector<PendingRangeAccess> pendingRangeAccess;
    struct PendingSparse {
        FrameCaptureHook::SparseBindState state;
    };
    std::mutex sparseMutex;
    std::vector<PendingSparse> pendingSparse;
    bool flushingSparse = false;
    std::uint64_t mappingFingerprint = 0;
};

}

#endif
