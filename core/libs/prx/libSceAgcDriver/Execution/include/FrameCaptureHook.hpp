#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMECAPTUREHOOK_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMECAPTUREHOOK_HPP

#include <array>
#include <cstdint>
#include <span>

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
};

struct Range {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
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
    std::uint32_t args[3] = {};
    std::uint32_t flags = 0;
    std::span<const Descriptor> descriptors;
    std::span<const Range> ranges;
    std::span<const std::uint32_t> userData;
    std::span<const std::uint32_t> flattenedSrt;
    std::uint32_t shaderDataDwords = 0;
};

using Sink = void (*)(const OperationState&);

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

}

#endif
