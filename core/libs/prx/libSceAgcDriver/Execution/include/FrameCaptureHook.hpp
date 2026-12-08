#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMECAPTUREHOOK_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMECAPTUREHOOK_HPP

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace AgcDriver::FrameCaptureHook {

// A host-side observation of one compute dispatch or draw. The renderer fills
// this from the same state it uses to build the Vulkan command, so a capture
// describes exactly what the shader saw: descriptor words, resolved guest
// ranges, dispatch/draw parameters, wave/lane configuration and the recorder
// serials. Large byte ranges stay in the normal frame-capture memory image.
enum class Operation : std::uint32_t {
    ComputeDirect = 1,
    ComputeIndirect = 2,
    ComputeIndirectThreads = 3,
    Draw = 4,
};

enum class DescriptorKind : std::uint32_t {
    Buffer = 0,
    Image = 1,
    Sampler = 2,
};

struct Descriptor {
    DescriptorKind kind = DescriptorKind::Buffer;
    std::uint32_t index = 0;
    std::uint32_t count = 0;
    std::uint32_t words[8] = {};
    // Optional access metadata. 0 means the emit site did not supply it and
    // the recorder infers a conservative direction. Bit 0 = read, bit 1 =
    // write; FrameRecorder maps those to FrameRangeDirection values.
    std::uint32_t access = 0;
};

struct Range {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
    // Optional descriptor identity and access metadata for targeted
    // producer/consumer tracking. A default-constructed Range keeps the old
    // {address, size} aggregate initialization working.
    std::uint32_t descriptorKind = 0;
    std::uint32_t descriptorIndex = 0;
    std::uint32_t access = 0;
};

struct OperationState {
    Operation operation = Operation::ComputeDirect;
    std::uint32_t stage = 0;
    std::uint64_t shaderHash = 0;
    std::uint64_t moduleId = 0;
    std::uint32_t waveSize = 0;
    std::uint32_t hostSubgroupSize = 0;
    std::uint32_t lanePairs = 0;
    std::array<std::uint32_t, 3> groups = {};
    std::array<std::uint32_t, 3> threads = {};
    std::array<std::uint32_t, 3> dispatchThreads = {};
    std::uint64_t argsAddress = 0;
    // Renderer-supplied indirect argument range. When zero the recorder derives
    // 12 bytes for a compute dispatch and records the source range explicitly;
    // it never invents values it could not observe.
    std::uint32_t argsBytes = 0;
    std::uint32_t args[5] = {};
    std::uint32_t indirectFlags = 0;
    std::uint32_t flags = 0;
    std::span<const Descriptor> descriptors;
    std::span<const Range> ranges;
    std::span<const std::uint32_t> userData;
    std::span<const std::uint32_t> flattenedSrt;
    std::uint32_t shaderDataDwords = 0;
};

using Sink = void (*)(const OperationState&);

// Sparse bind/unbind observation. A renderer seam may emit this from its
// actual sparse bind path; when no safe seam exists the recorder emits a
// guest-range record with RendererObserved clear and documents the limitation.
// The natural owner call site is the guest-mirror bind/unbind path in
// core/kyty/graphics/host_gpu/renderer/cache/guestMirror.cpp, where the
// buffer, virtual page, binding cookie, offset and queue family are known.
enum class SparseResourceKind : std::uint32_t {
    GuestRange = 0,
    Buffer = 1,
    Image = 2,
};

struct SparseBindState {
    SparseResourceKind resource = SparseResourceKind::GuestRange;
    std::uint64_t resourceId = 0;
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::uint64_t pageSize = 0;
    std::uint64_t bindingId = 0;
    std::uint64_t offset = 0;
    std::uint32_t queueFamily = 0;
    bool bind = false;
    bool rendererObserved = true;
    std::uint32_t flags = 0;
};

using SparseSink = void (*)(const SparseBindState&);

// Vulkan device identity published by the renderer/device-creation path. The
// recorder cannot see the renderer's GraphicContext, so the owner of the
// device creation path should call PublishDeviceIdentity() once after the
// Vulkan device is created. In this tree that is the KytyShim EntryGpu.cpp
// Initialize() path, where `presenter.Renderer().GetGraphics()` is available
// together with Libs::Graphics::GetVulkanDeviceIdentity(); fill vendorId,
// deviceId, driverVersion, driverId, apiVersion, queueFamily, deviceType,
// subgroupSize, pipelineCacheUuid and the capability bits below, then set
// available=true. Absent a publisher, capture.json keeps device:"unknown" and
// marks the identity unavailable rather than guessing.
enum class DeviceCapability : std::uint64_t {
    SparseBinding = 1ull << 0u,
    SparseResidencyBuffer = 1ull << 1u,
    SparseResidencyImage = 1ull << 2u,
    SubgroupSizeControl = 1ull << 4u,
    RayQuery = 1ull << 5u,
    MeshShader = 1ull << 6u,
    ExternalMemoryHost = 1ull << 8u,
};

struct DeviceIdentity {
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
    std::array<char, 256> name{};
    std::array<char, 128> driverName{};
    std::array<char, 256> driverInfo{};
};

// Header-only so both kyty_gpu and the shim can publish/read without a link
// dependency. The recorder reads this at capture start and at finish.
inline DeviceIdentity& DeviceIdentitySlot() noexcept {
    static DeviceIdentity identity;
    return identity;
}

inline void PublishDeviceIdentity(const DeviceIdentity& identity) noexcept {
    DeviceIdentitySlot() = identity;
}

inline const DeviceIdentity& GetDeviceIdentity() noexcept {
    return DeviceIdentitySlot();
}

// Header-only so kyty_gpu can emit without a link dependency on the shim.
inline Sink& SinkSlot() noexcept {
    static Sink sink = nullptr;
    return sink;
}

inline void SetSink(Sink sink) noexcept {
    SinkSlot() = sink;
}

inline bool Active() noexcept {
    return SinkSlot() != nullptr;
}

inline void Emit(const OperationState& state) {
    if (const auto sink = SinkSlot()) sink(state);
}

inline SparseSink& SparseSinkSlot() noexcept {
    static SparseSink sink = nullptr;
    return sink;
}

inline void SetSparseSink(SparseSink sink) noexcept {
    SparseSinkSlot() = sink;
}

inline bool SparseActive() noexcept {
    return SparseSinkSlot() != nullptr;
}

inline void EmitSparseBind(const SparseBindState& state) {
    if (const auto sink = SparseSinkSlot()) sink(state);
}

}

#endif
