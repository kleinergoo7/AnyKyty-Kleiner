#include "prx/libSceAgcDriver/Execution/include/FrameRecorder.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/TraceRevision.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libkernel/include/Api.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <tuple>
#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include "prx/libc/include/specifics/linux/HostMapping.hpp"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#endif

namespace AgcDriver {
namespace {

constexpr auto WaitLimit = std::chrono::seconds(10);
[[maybe_unused]] const int CaptureModuleLoadLog =
    (std::fprintf(stderr, "[frame-capture] recorder module loaded\n"), 0);
constexpr std::uint64_t MinimumFreeBytes = std::uint64_t{4} << 30;
constexpr std::size_t PageBytes = 4096;

bool SnapshotMemoryMode(const char* text) {
    if (text == nullptr || *text == '\0') return false;
    const std::string_view value(text);
    if (value == "snapshot" || value == "snapshots" || value == "1") return true;
    if (value == "delta" || value == "0") return false;
    throw std::runtime_error("frame capture: APS5_FRAME_CAPTURE_MEMORY must be delta or snapshot");
}

std::uint64_t Number(const char* text, std::uint64_t fallback) {
    if (text == nullptr || *text == '\0') return fallback;
    const std::string_view value(text);
    std::uint64_t parsed = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != value.data() + value.size()) {
        throw std::runtime_error("frame capture: invalid number " + std::string(value));
    }
    return parsed;
}

std::uint64_t Address(const void* pointer) {
    return reinterpret_cast<std::uintptr_t>(pointer);
}

std::string JsonString(std::string_view value) {
    std::string out = "\"";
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
    out += '"';
    return out;
}

std::string CaptureSettings() {
    static constexpr std::array names{
        "ANYPS5_GPU", "ANYPS5_REQUIRE_VULKAN", "KYTY_ASYNC_PIPELINES", "KYTY_COMPILE_WORKERS",
        "KYTY_SHADER_CACHE", "KYTY_PIPELINE_MANIFEST", "KYTY_PIPELINE_BINARIES", "KYTY_NATIVE_RT",
        "KYTY_DEBUG_LOOP_ITERATIONS", "KYTY_GUARD_PIXEL_LOOPS", "KYTY_WAVE_SPLIT_CHECK",
        "KYTY_FALLBACKS", "KYTY_MEMORY_BUDGET_MB", "KYTY_GUEST_MIRROR_MAX_MIB",
        "APS5_FRAME_CAPTURE_RANGES", "APS5_FRAME_CAPTURE_AT_PRESENT",
        "APS5_FRAME_CAPTURE_AFTER_MS", "APS5_FRAME_CAPTURE_DURATION_MS",
        "APS5_FRAME_CAPTURE_REGISTERS", "APS5_FRAME_CAPTURE_MEMORY",
        "APS5_FRAME_CAPTURE_ONLY_RANGES",
    };
    std::string out;
    for (const auto* name : names) {
        const auto* value = std::getenv(name);
        if (value == nullptr) continue;
        if (!out.empty()) out += ',';
        out += JsonString(name);
        out += ':';
        out += JsonString(value);
    }
    return out;
}

std::pair<std::uint64_t, std::uint64_t> Progress() {
    std::uint64_t accepted = 0;
    std::uint64_t completed = 0;
    AgcDriverSerialProgress_nid_postfix(&accepted, &completed);
    return {accepted, completed};
}

bool WaitForIdle() {
    const auto deadline = std::chrono::steady_clock::now() + WaitLimit;
    do {
        const auto [accepted, completed] = Progress();
        if (accepted == completed) return true;
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

struct SettledHold {
    bool held;

    explicit SettledHold(bool requireIdle)
        : held((!requireIdle || WaitForIdle()) && AgcDriverHoldSettled_nid_postfix(
              std::chrono::duration_cast<std::chrono::milliseconds>(WaitLimit).count())) {}
    ~SettledHold() {
        if (held) AgcDriverReleaseSettled_nid_postfix();
    }
    SettledHold(const SettledHold&) = delete;
    SettledHold& operator=(const SettledHold&) = delete;
};

std::uint64_t Hash(std::span<const std::byte> bytes) {
    std::uint64_t value = 0xcbf29ce484222325ull;
    while (bytes.size() >= sizeof(std::uint64_t)) {
        std::uint64_t word = 0;
        std::memcpy(&word, bytes.data(), sizeof(word));
        value = (value ^ word) * 0x100000001b3ull;
        bytes = bytes.subspan(sizeof(word));
    }
    for (const auto byte : bytes) value = (value ^ static_cast<std::uint64_t>(byte)) * 0x100000001b3ull;
    return value;
}

constexpr std::size_t MaxCommandBufferBytes = std::size_t{4} << 20;
constexpr std::size_t MaxRegisterWrites = 1u << 16u;
constexpr std::uint32_t Pm4RegisterSelectorMask = 0x70000000u;

std::uint32_t NormalizePm4Register(std::uint32_t offset) {
    return offset & ~Pm4RegisterSelectorMask;
}

std::size_t Pm4PacketWords(std::uint32_t header) {
    if ((header >> 30u) == 2u || header == 0xffff1000u) return 1;
    if ((header >> 30u) == 0u) return 1;
    return static_cast<std::size_t>((header >> 16u) & 0x3fffu) + 2u;
}

struct ParsedRegisterWrite {
    FrameRegisterSpace space = FrameRegisterSpace::Context;
    std::uint32_t offset = 0;
    std::uint32_t value = 0;
    std::uint32_t opcode = 0;
    std::uint32_t index = 0;
    bool indirect = false;
};

FrameRegisterSpace RegisterSpaceForOpcode(std::uint32_t opcode) {
    switch (opcode) {
    case 0x69: case 0x9f: return FrameRegisterSpace::Context;
    case 0x64: case 0x79: case 0x7a: return FrameRegisterSpace::Uconfig;
    case 0x76: case 0x63: return FrameRegisterSpace::Shader;
    case 0x68: return FrameRegisterSpace::Config;
    case 0x78: return FrameRegisterSpace::Queue;
    default: return FrameRegisterSpace::Context;
    }
}

std::vector<ParsedRegisterWrite> ParsePm4RegisterWrites(std::span<const std::uint32_t> words,
                                                       const std::function<bool(std::uint64_t, std::span<std::byte>)>& read,
                                                       bool* truncated) {
    std::vector<ParsedRegisterWrite> writes;
    *truncated = false;
    for (std::size_t cursor = 0; cursor < words.size();) {
        const auto header = words[cursor];
        const auto packetWords = Pm4PacketWords(header);
        if (packetWords == 0 || cursor + packetWords > words.size()) {
            *truncated = true;
            break;
        }
        const auto packet = words.subspan(cursor, packetWords);
        cursor += packetWords;
        if ((header >> 30u) != 3u || packetWords < 3) continue;
        const auto opcode = (header >> 8u) & 0xffu;
        const bool direct = opcode == 0x68 || opcode == 0x69 || opcode == 0x76 || opcode == 0x78 || opcode == 0x79 || opcode == 0x7a;
        const bool indirect = opcode == 0x63 || opcode == 0x64 || opcode == 0x9f;
        if (!direct && !indirect) continue;
        if (direct) {
            const auto space = RegisterSpaceForOpcode(opcode);
            auto offset = opcode == 0x7a ? (packet[1] & 0x0fffffffu) : NormalizePm4Register(packet[1]);
            for (std::size_t value = 2; value < packet.size(); ++value) {
                if (writes.size() >= MaxRegisterWrites) {
                    *truncated = true;
                    return writes;
                }
                writes.push_back({space, offset + static_cast<std::uint32_t>(value - 2),
                                  packet[value], opcode, static_cast<std::uint32_t>(value - 2), false});
            }
            continue;
        }
        if (packet.size() < 5) continue;
        const auto address = (static_cast<std::uint64_t>(packet[1]) & 0xfffffffcu) |
                             (static_cast<std::uint64_t>(packet[2]) << 32u);
        const auto control = packet[3];
        const auto count = packet[4] & 0x3fffu;
        if (count == 0) continue;
        const bool interleaved = (control & 0x80000000u) != 0;
        const auto dwords = static_cast<std::size_t>(count) * (interleaved ? 2u : 1u);
        std::vector<std::byte> storage(dwords * sizeof(std::uint32_t));
        if (!read(address, storage)) {
            *truncated = true;
            continue;
        }
        const auto* data = reinterpret_cast<const std::uint32_t*>(storage.data());
        for (std::uint32_t index = 0; index < count; ++index) {
            if (writes.size() >= MaxRegisterWrites) {
                *truncated = true;
                return writes;
            }
            const auto raw = interleaved ? data[index * 2] : ((control & 0xffffu) + index);
            const auto value = interleaved ? data[index * 2 + 1] : data[index];
            writes.push_back({RegisterSpaceForOpcode(opcode), NormalizePm4Register(raw), value,
                              opcode, index, true});
        }
    }
    return writes;
}

std::optional<std::pair<std::uint64_t, std::uint64_t>> DescriptorGuestRange(const FrameCaptureHook::Descriptor& descriptor) {
    if (descriptor.count < 2) return std::nullopt;
    if (descriptor.kind == FrameCaptureHook::DescriptorKind::Buffer) {
        if (descriptor.count < 3) return std::nullopt;
        const auto address = static_cast<std::uint64_t>(descriptor.words[0]) |
                             (static_cast<std::uint64_t>(descriptor.words[1] & 0xffffu) << 32u);
        if (address == 0) return std::nullopt;
        const auto stride = (descriptor.words[1] >> 16u) & 0x3fffu;
        const auto records = descriptor.words[2];
        const auto bytes = stride == 0 ? static_cast<std::uint64_t>(records)
                                       : static_cast<std::uint64_t>(stride) * records;
        return std::pair{address, bytes};
    }
    if (descriptor.kind == FrameCaptureHook::DescriptorKind::Image) {
        const auto base = ((static_cast<std::uint64_t>(descriptor.words[0]) |
                            (static_cast<std::uint64_t>(descriptor.words[1]) << 32u)) &
                           0xffffffffffull)
                          << 8u;
        if (base == 0) return std::nullopt;
        // The image extent is not needed to attribute a watched range; the
        // recorder records the intersection with the watched range itself.
        return std::pair{base, std::uint64_t{0}};
    }
    return std::nullopt;
}

template <std::size_t Size>
std::string Bounded(const std::array<char, Size>& text) {
    std::size_t length = 0;
    while (length < text.size() && text[length] != '\0') ++length;
    return std::string(text.data(), length);
}

FrameDeviceIdentity ConvertIdentity(const FrameCaptureHook::DeviceIdentity& source) {
    FrameDeviceIdentity identity;
    identity.available = source.available;
    identity.vendorId = source.vendorId;
    identity.deviceId = source.deviceId;
    identity.driverVersion = source.driverVersion;
    identity.driverId = source.driverId;
    identity.apiVersion = source.apiVersion;
    identity.queueFamily = source.queueFamily;
    identity.deviceType = source.deviceType;
    identity.subgroupSize = source.subgroupSize;
    identity.capabilities = source.capabilities;
    identity.pipelineCacheUuid = source.pipelineCacheUuid;
    identity.name = Bounded(source.name);
    identity.driverName = Bounded(source.driverName);
    identity.driverInfo = Bounded(source.driverInfo);
    return identity;
}

std::runtime_error UnsupportedRange(std::uint64_t address) {
    char text[96];
    std::snprintf(text, sizeof(text), "cannot read coherent guest memory at 0x%llx", static_cast<unsigned long long>(address));
    return std::runtime_error(text);
}

void CheckSharedRange(std::uint64_t first, std::uint64_t end) {
    for (auto at = first; at < end;) {
        VirtualQueryInfo info{};
        if (sceKernelVirtualQuery(reinterpret_cast<const void*>(at), 0, &info, sizeof(info)) != 0 ||
            !info.is_direct || info.end <= at) {
            throw std::runtime_error("a shared guest mapping has no replayable direct memory identity");
        }
        const auto stop = std::min<std::uint64_t>(end, info.end);
        if (DirectMemoryAliased_nid_postfix(at, stop - at)) {
            throw std::runtime_error("aliased guest allocations cannot be replayed faithfully");
        }
        at = stop;
    }
}

}

FrameRecorder* FrameRecorder::Active() {
    static FrameRecorder* const recorder = []() -> FrameRecorder* {
        const char* directory = std::getenv("APS5_FRAME_CAPTURE");
        if (directory == nullptr || *directory == '\0') return nullptr;
        const char* trigger = std::getenv("APS5_FRAME_CAPTURE_TRIGGER");
        FrameCaptureTriggerConfig triggerConfig;
        triggerConfig.atFlip = Number(std::getenv("APS5_FRAME_CAPTURE_AT_FLIP"), 1);
        triggerConfig.frames = Number(std::getenv("APS5_FRAME_CAPTURE_FRAMES"), 10);
        triggerConfig.afterMs = Number(std::getenv("APS5_FRAME_CAPTURE_AFTER_MS"), 0);
        triggerConfig.atPresent = Number(std::getenv("APS5_FRAME_CAPTURE_AT_PRESENT"), 0) != 0;
        triggerConfig.triggerFile = trigger != nullptr && *trigger != '\0';
        if (triggerConfig.frames == 0) throw std::runtime_error("frame capture: APS5_FRAME_CAPTURE_FRAMES must be at least 1");
        const char* ranges = std::getenv("APS5_FRAME_CAPTURE_RANGES");
        auto watched = ParseFrameCaptureRanges(ranges != nullptr ? ranges : "");
        const auto durationMs = Number(std::getenv("APS5_FRAME_CAPTURE_DURATION_MS"), 0);
        RegisterCaptureMode registerMode = RegisterCaptureMode::Targeted;
        if (const char* registers = std::getenv("APS5_FRAME_CAPTURE_REGISTERS"); registers != nullptr) {
            const std::string_view mode(registers);
            if (mode == "0" || mode == "off" || mode == "none") registerMode = RegisterCaptureMode::Off;
            else if (mode == "all") registerMode = RegisterCaptureMode::All;
            else if (mode == "targeted" || mode == "1") registerMode = RegisterCaptureMode::Targeted;
            else throw std::runtime_error("frame capture: APS5_FRAME_CAPTURE_REGISTERS must be off, targeted or all");
        }
        StartFrameCaptureSerials();
        auto capture = std::unique_ptr<FrameRecorder>(new FrameRecorder(
            directory, trigger != nullptr ? trigger : "", triggerConfig, std::move(watched), durationMs, registerMode,
            SnapshotMemoryMode(std::getenv("APS5_FRAME_CAPTURE_MEMORY")),
            Number(std::getenv("APS5_FRAME_CAPTURE_ONLY_RANGES"), 0) != 0,
            Number(std::getenv("APS5_FRAME_CAPTURE_SNAPSHOT_MS"), 0),
            Number(std::getenv("APS5_FRAME_CAPTURE_SAMPLE_MS"), 0)));
        return capture.release();
    }();
    return recorder != nullptr && !recorder->done.load(std::memory_order_acquire) ? recorder : nullptr;
}

FrameRecorder::FrameRecorder(std::filesystem::path directory, std::filesystem::path trigger,
                             FrameCaptureTriggerConfig triggerConfig, std::vector<FrameCaptureRange> watchedRanges,
                             std::uint64_t durationMs, RegisterCaptureMode registerMode, bool snapshotMemory, bool onlyWatched,
                             std::uint64_t snapshotIntervalMs, std::uint64_t sampleIntervalMs)
    : directory(std::move(directory)), trigger(std::move(trigger)), triggerConfig(triggerConfig),
      watchedRanges(std::move(watchedRanges)), durationMs(durationMs), registerMode(registerMode),
      snapshotMemory(snapshotMemory), onlyWatched(onlyWatched), snapshotIntervalMs(snapshotIntervalMs),
      samplerOnly(sampleIntervalMs != 0 && snapshotMemory), sampleIntervalMs(sampleIntervalMs),
      origin(std::chrono::steady_clock::now()), frames(triggerConfig.frames) {
    // Snapshots read host backing only. The renderer readback is illegal on the
    // GPU/CP thread and unsafe from a helper thread; GPU-local ranges therefore
    // need a future GPU-thread readback and stay visibly zero/unreadable here.
    SetFrameCaptureBackingOnly(snapshotMemory);
    if (samplerOnly) {
        writer = std::make_unique<FrameCaptureWriter>(this->directory);
        hostCapture.store(true, std::memory_order_release);
        collectRanges(ranges);
        std::fprintf(stderr, "[frame-capture] sampler: every %llu ms, ranges=%zu\n",
                     static_cast<unsigned long long>(sampleIntervalMs), ranges.size());
        std::thread([this] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(this->sampleIntervalMs));
                try {
                    std::lock_guard lock(mutex);
                    snapshotRanges(++memoryGroups);
                    std::fprintf(stderr, "[frame-capture] sampler snapshot group %llu\n",
                                 static_cast<unsigned long long>(memoryGroups));
                } catch (const std::exception& failure) {
                    std::fprintf(stderr, "[frame-capture] sampler snapshot failed: %s\n", failure.what());
                }
            }
        }).detach();
        return;
    }
    if (triggerConfig.afterMs == 0 && durationMs == 0 && !triggerConfig.triggerFile) return;
    std::fprintf(stderr, "[frame-capture] armed: after_ms=%llu duration_ms=%llu snapshot=%d ranges=%zu\n",
                 static_cast<unsigned long long>(triggerConfig.afterMs),
                 static_cast<unsigned long long>(durationMs), snapshotMemory ? 1 : 0, watchedRanges.size());
    std::thread([this] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (done.load(std::memory_order_acquire)) return;
            try {
                std::lock_guard lock(mutex);
                if (state == State::Waiting) {
                    if (this->triggerConfig.triggerFile) {
                        if (shouldStartLocked(FrameCaptureStartEvent::Timer)) start();
                        continue;
                    }
                    if (this->triggerConfig.afterMs == 0 ||
                        (!this->snapshotMemory && unrecordedAccepts != 0)) continue;
                    const auto elapsedMs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - origin).count());
                    if (elapsedMs < this->triggerConfig.afterMs) continue;
                    if (shouldStartLocked(FrameCaptureStartEvent::Timer)) {
                        std::fprintf(stderr, "[frame-capture] timer trigger at %llu ms\n",
                                     static_cast<unsigned long long>(elapsedMs));
                        start();
                    }
                } else if (state == State::Recording) {
                    maybeStopAtDurationLocked();
                    if (this->snapshotIntervalMs != 0) {
                        const auto nowMs = static_cast<std::uint64_t>(
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - origin).count());
                        if (nowMs >= nextSnapshotMs) {
                            nextSnapshotMs = nowMs + this->snapshotIntervalMs;
                            snapshotRanges(++memoryGroups);
                            std::fprintf(stderr, "[frame-capture] periodic snapshot at %llu ms (group %llu)\n",
                                         static_cast<unsigned long long>(nowMs),
                                         static_cast<unsigned long long>(memoryGroups));
                        }
                    }
                }
            } catch (const std::exception& failure) {
                stop(failure.what());
            }
        }
    }).detach();
}

FrameCall FrameRecorder::make(FrameCallKind kind) const {
    FrameCall call;
    call.kind = kind;
    call.timeNs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - origin).count());
    call.thread = 1;
    return call;
}

void FrameRecorder::RegisterShader(const Shader* shader, const std::function<void()>& accept) {
    auto call = make(FrameCallKind::RegisterShader);
    call.address = Address(shader);
    record(std::move(call), accept);
}

void FrameRecorder::ResolveShaderAbi(const Shader* shader, std::span<const ShaderRegister> context, std::span<const ShaderRegister> primitive) {
    auto call = make(FrameCallKind::ResolveShaderAbi);
    call.address = Address(shader);
    call.context.assign(context.begin(), context.end());
    call.primitive.assign(primitive.begin(), primitive.end());
    record(std::move(call));
}

void FrameRecorder::ResolveGraphicsStagesAbi(std::span<const Shader* const> stages, std::span<const ShaderRegister> context, std::span<const ShaderRegister> primitive) {
    auto call = make(FrameCallKind::ResolveGraphicsStagesAbi);
    for (const auto* stage : stages) call.values.push_back(Address(stage));
    call.context.assign(context.begin(), context.end());
    call.primitive.assign(primitive.begin(), primitive.end());
    record(std::move(call));
}

void FrameRecorder::ResolveGraphicsAbi(const Shader* vertex, const Shader* pixel, std::uint32_t primitiveType) {
    auto call = make(FrameCallKind::ResolveGraphicsAbi);
    call.values = {Address(vertex), Address(pixel), primitiveType};
    record(std::move(call));
}

void FrameRecorder::RegisterVideoOutput(std::uint32_t handle, const std::function<void()>& accept) {
    auto call = make(FrameCallKind::RegisterVideoOutput);
    call.values = {handle};
    record(std::move(call), accept);
}

void FrameRecorder::UnregisterVideoOutput(std::uint32_t handle, const std::function<void()>& accept) {
    auto call = make(FrameCallKind::UnregisterVideoOutput);
    call.values = {handle};
    record(std::move(call), accept);
}

void FrameRecorder::SetTessellationFactorRing(std::uint64_t address, std::uint32_t size, const std::function<void()>& accept) {
    std::lock_guard lock(mutex);
    accept();
    if (state == State::Done) return;
    auto call = make(FrameCallKind::SetTessellationFactorRing);
    call.address = address;
    call.size = size;
    if (state == State::Waiting) {
        initialTessellationRing = std::move(call);
        return;
    }
    try {
        if (!snapshotMemory) emitMemory(false);
        write(std::move(call));
    } catch (const std::exception& failure) {
        stop(failure.what());
    }
}

void FrameRecorder::Submit(const Packet& packet, std::uint32_t queue, const std::function<bool()>& accept) {
    auto call = make(FrameCallKind::Submit);
    call.queue = queue;
    call.address = Address(packet.addr);
    call.size = packet.dw_num;
    call.flags = packet.flags;
    try {
        maybeStartAtEvent(FrameCaptureStartEvent::Submit);
    } catch (const std::exception& failure) {
        stop(failure.what());
    }
    handOff(std::move(call), accept);
}

bool FrameRecorder::shouldStartLocked(FrameCaptureStartEvent event) {
    if (state != State::Waiting) return false;
    const auto elapsedMs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - origin).count());
    FrameCaptureTriggerState input;
    input.event = event;
    input.elapsedMs = elapsedMs;
    input.boundaries = boundaries;
    if (!trigger.empty()) {
        std::ifstream file(trigger);
        if (file) {
            input.triggerFileSeen = true;
            std::uint64_t requested = 0;
            if (file >> requested && requested != 0) input.triggerFrames = requested;
        }
    }
    auto config = triggerConfig;
    const auto reason = EvaluateFrameCaptureTrigger(config, input);
    if (reason == FrameCaptureStartReason::None) return false;
    triggerConfig = config;
    frames = config.frames;
    startReason = reason;
    return true;
}

void FrameRecorder::maybeStartAtEvent(FrameCaptureStartEvent event) {
    {
        std::lock_guard lock(mutex);
        if (!shouldStartLocked(event)) return;
        if (!snapshotMemory && unrecordedAccepts != 0) return;
        start();
        return;
    }
}

void FrameRecorder::Flip(const FlipInfo& info, const std::function<void()>& accept) {
    auto call = make(FrameCallKind::Flip);
    call.cpuFlip = true;
    call.values = {info.handle, static_cast<std::uint64_t>(info.index), info.mode, static_cast<std::uint64_t>(info.argument)};
    handOff(std::move(call), [&] {
        accept();
        return true;
    });
}

std::uint32_t FrameRecorder::ReserveEopFlip(const FlipInfo& info, const std::function<std::uint32_t()>& reserve) {
    std::lock_guard lock(mutex);
    const auto token = reserve();
    reserveEopFlipLocked(info, token);
    return token;
}

void FrameRecorder::reserveEopFlipLocked(const FlipInfo& info, std::uint32_t token) {
    if (token == 0 || state == State::Done) return;
    auto call = make(FrameCallKind::ReserveEopFlip);
    call.values = {info.handle, static_cast<std::uint64_t>(info.index), info.mode, static_cast<std::uint64_t>(info.argument), token};
    try {
        if (state == State::Waiting) {
            const auto pending = FrameCapturePendingEopTokens();
            std::erase_if(reservations, [&](const auto& entry) { return std::ranges::find(pending, entry.first) == pending.end(); });
            reservations.emplace(token, std::move(call));
            return;
        }
        write(std::move(call));
    } catch (const std::exception& failure) {
        stop(failure.what());
    }
}

void FrameRecorder::Suspend(const std::function<void()>& accept) {
    handOff(make(FrameCallKind::Suspend), [&] {
        accept();
        return false;
    });
}

void FrameRecorder::PresentBuffer(const DisplayBuffer& buffer) {
    bool startNeeded = false;
    bool recordPresent = false;
    {
        std::lock_guard lock(mutex);
        if (state == State::Waiting) {
            startNeeded = shouldStartLocked(FrameCaptureStartEvent::Present) &&
                          (snapshotMemory || unrecordedAccepts == 0);
        } else if (state == State::Recording) {
            recordPresent = true;
        }
    }
    if (startNeeded) {
        try {
            std::lock_guard lock(mutex);
            if (state == State::Waiting && (snapshotMemory || unrecordedAccepts == 0)) start();
        } catch (const std::exception& failure) {
            stop(failure.what());
        }
    }
    {
        std::lock_guard lock(displayMutex);
        if (collectDisplay) displayBuffers[buffer.address] = buffer;
    }
    if (recordPresent) {
        std::lock_guard lock(mutex);
        if (state != State::Recording) return;
        auto call = make(FrameCallKind::Present);
        call.address = buffer.address;
        call.size = AgcDriverDisplayBufferSize_nid_postfix(buffer);
        call.values = {buffer.pixelFormat, buffer.width, buffer.height, buffer.tilingMode,
                       static_cast<std::uint64_t>(FramePresentFlags::OutOfBand)};
        try {
            flushSparseLocked();
            if (!snapshotMemory) emitMemory(false);
            write(std::move(call));
            if (!snapshotMemory) maybeStopAtDurationLocked();
        } catch (const std::exception& failure) {
            stop(failure.what());
        }
    }
}

void FrameRecorder::maybeStopAtDurationLocked() {
    if (state != State::Recording || durationMs == 0 || stoppedAtDuration) return;
    const auto elapsedMs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - origin).count());
    if (elapsedMs - std::min(elapsedMs, startedAtMs) < durationMs) return;
    stoppedAtDuration = true;
    try {
        finish();
    } catch (const std::exception& failure) {
        stop(failure.what());
    }
}

std::uint64_t FrameRecorder::write(FrameCall call) {
    if (!memoryStale && !onlyWatched && call.kind == FrameCallKind::Submit &&
        !covers(call.address, call.size * sizeof(std::uint32_t))) {
        throw std::runtime_error("the submitted command buffer is outside captured memory");
    }
    if (!memoryStale && !onlyWatched && call.kind == FrameCallKind::SetTessellationFactorRing &&
        !covers(call.address, call.size)) {
        throw std::runtime_error("the tessellation factor ring is outside captured memory");
    }
    if (!memoryStale && !onlyWatched &&
        (call.kind == FrameCallKind::RegisterShader || call.kind == FrameCallKind::ResolveShaderAbi) &&
        call.address != 0 && !covers(call.address, sizeof(Shader))) {
        throw std::runtime_error("a shader registration header is outside captured memory");
    }
    call.ordinal = ordinal.fetch_add(1, std::memory_order_relaxed) + 1;
    std::tie(call.accepted, call.completed) = Progress();
    writer->WriteCall(call);
    const auto assigned = call.ordinal;
    if (call.kind == FrameCallKind::Submit) {
        try {
            writeCommandBufferRecords(call);
        } catch (const std::exception& failure) {
            std::fprintf(stderr, "[frame-capture] command-buffer parse dropped: %s\n", failure.what());
        }
    }
    return assigned;
}

void FrameRecorder::writeCommandBufferRecords(const FrameCall& submit) {
    if (registerMode == RegisterCaptureMode::Off || memoryStale || submit.size == 0) return;
    const auto bytes = static_cast<std::uint64_t>(submit.size) * sizeof(std::uint32_t);
    const bool targeted = watched(submit.address, bytes);
    if (registerMode == RegisterCaptureMode::Targeted && !targeted) return;
    const auto readable = std::min<std::uint64_t>(bytes, MaxCommandBufferBytes);
    std::vector<std::uint32_t> storage(static_cast<std::size_t>(readable / sizeof(std::uint32_t)));
    const auto storageBytes = std::span<std::byte>(reinterpret_cast<std::byte*>(storage.data()),
                                                   storage.size() * sizeof(std::uint32_t));
    if (!ReadFrameCaptureMemory(submit.address, storageBytes)) {
        auto call = make(FrameCallKind::CommandBuffer);
        call.address = submit.address;
        call.size = submit.size;
        call.queue = submit.queue;
        call.values = {submit.ordinal, submit.size, 0,
                       static_cast<std::uint64_t>(FrameCommandBufferFlags::Unreadable) |
                           static_cast<std::uint64_t>(targeted ? FrameCommandBufferFlags::Targeted : 0) |
                           static_cast<std::uint64_t>(writingPrologue ? FrameCommandBufferFlags::OutOfBand : 0)};
        write(std::move(call));
        return;
    }
    bool parseTruncated = false;
    const auto words = std::span<const std::uint32_t>(storage.data(), storage.size());
    const auto read = [](std::uint64_t address, std::span<std::byte> destination) {
        return ReadFrameCaptureMemory(address, destination);
    };
    auto writes = ParsePm4RegisterWrites(words, read, &parseTruncated);
    if (readable < bytes) parseTruncated = true;
    std::uint64_t flags = 0;
    if (targeted) flags |= FrameCommandBufferFlags::Targeted;
    if (writingPrologue) flags |= FrameCommandBufferFlags::OutOfBand;
    if (parseTruncated || writes.size() == MaxRegisterWrites) flags |= FrameCommandBufferFlags::Truncated;
    if (!writes.empty()) flags |= FrameCommandBufferFlags::RegisterWrites;
    auto buffer = make(FrameCallKind::CommandBuffer);
    buffer.address = submit.address;
    buffer.size = submit.size;
    buffer.queue = submit.queue;
    buffer.values = {submit.ordinal, submit.size, writes.size(), flags};
    write(std::move(buffer));
    for (const auto& parsed : writes) {
        auto call = make(FrameCallKind::RegisterWrite);
        call.address = submit.address;
        call.size = submit.size;
        call.queue = submit.queue;
        call.flags = 0;
        if (FrameRegisterIsFsr(parsed.space, parsed.offset)) call.flags |= FrameRegisterWriteFlags::Fsr;
        if (FrameRegisterIsFsrWindow(parsed.space, parsed.offset)) call.flags |= FrameRegisterWriteFlags::FsrWindow;
        if (writingPrologue) call.flags |= FrameRegisterWriteFlags::OutOfBand;
        if (targeted) call.flags |= FrameRegisterWriteFlags::Targeted;
        if (parsed.indirect) call.flags |= FrameRegisterWriteFlags::Indirect;
        call.values = {static_cast<std::uint64_t>(parsed.space), parsed.offset, parsed.value,
                       parsed.opcode, parsed.index, submit.ordinal};
        write(std::move(call));
    }
}

bool FrameRecorder::watched(std::uint64_t address, std::uint64_t bytes) const {
    return !WatchedFrameCaptureOverlaps(address, bytes, watchedRanges).empty();
}

void FrameRecorder::HostCaptureThunk(const FrameCaptureHook::OperationState& state) {
    if (auto* recorder = Active()) recorder->HostCapture(state);
}

void FrameRecorder::SparseBindThunk(const FrameCaptureHook::SparseBindState& state) {
    if (auto* recorder = Active()) recorder->SparseBind(state);
}

void FrameRecorder::SparseBind(const FrameCaptureHook::SparseBindState& event) {
    // Called from the guest-mirror binder thread before it publishes the bind
    // completion. Reading guest memory or waiting for the GPU here can block
    // the binder while a GPU thread waits for it. Queue the event instead; the
    // recording thread flushes it on the next write. This must not take the
    // recorder mutex, which the recording thread can hold across a GPU settle.
    if (!hostCapture.load(std::memory_order_acquire)) return;
    std::lock_guard lock(sparseMutex);
    pendingSparse.push_back({event});
}

void FrameRecorder::flushSparseLocked() {
    if (flushingSparse) return;
    std::vector<PendingSparse> pending;
    {
        std::lock_guard lock(sparseMutex);
        if (pendingSparse.empty()) return;
        pending = std::move(pendingSparse);
        pendingSparse.clear();
    }
    flushingSparse = true;
    try {
        for (const auto& item : pending) writeSparseBind(item.state);
    } catch (...) {
        flushingSparse = false;
        throw;
    }
    flushingSparse = false;
}

std::uint64_t FrameRecorder::Fingerprint(const std::vector<Range>& ranges) {
    // FNV-1a over the range set that actually matters to replay. A no-op
    // allocation generation bump (for example a protection-only change that
    // does not alter the collected ranges) leaves this unchanged.
    std::uint64_t hash = 0xcbf29ce484222325ull;
    const auto mix = [&hash](std::uint64_t value) {
        for (int byte = 0; byte < 8; ++byte) {
            hash ^= (value >> (byte * 8)) & 0xffu;
            hash *= 0x100000001b3ull;
        }
    };
    for (const auto& range : ranges) {
        mix(range.address);
        mix(range.bytes);
        mix(range.access);
        mix(static_cast<std::uint64_t>(range.kind));
    }
    return hash;
}

bool FrameRecorder::MappingsChanged() {
    std::vector<Range> current;
    try {
        collectRanges(current);
    } catch (...) {
        // A range that can no longer be collected is a real mapping change.
        return true;
    }
    return Fingerprint(current) != mappingFingerprint;
}

void FrameRecorder::writeSparseBind(const FrameCaptureHook::SparseBindState& state, std::uint64_t supersededGroup) {
    const auto pages = state.pageSize != 0 ? (state.bytes + state.pageSize - 1) / state.pageSize : 0;
    auto call = make(FrameCallKind::SparseBind);
    call.address = state.address;
    call.size = state.bytes;
    call.queue = state.queueFamily;
    std::uint64_t flags = state.flags;
    if (state.bind) flags |= FrameSparseBindFlags::Bind;
    if (state.rendererObserved) flags |= FrameSparseBindFlags::RendererObserved;
    if (state.resource == FrameCaptureHook::SparseResourceKind::GuestRange) flags |= FrameSparseBindFlags::GuestRange;
    if (pages != 0) flags |= FrameSparseBindFlags::VirtualPages;
    call.flags = static_cast<std::uint32_t>(flags);
    call.values = {
        static_cast<std::uint64_t>(state.resource), state.resourceId, state.address, state.bytes,
        state.pageSize, state.bindingId, state.offset, pages, state.queueFamily, flags, supersededGroup,
    };
    write(std::move(call));
}

void FrameRecorder::HostCapture(const FrameCaptureHook::OperationState& state) {
    if (!hostCapture.load(std::memory_order_acquire)) return;
    std::lock_guard lock(hostMutex);
    if (!writer) return;
    const auto recordCall = [this](FrameCall call) {
        call.ordinal = ordinal.fetch_add(1, std::memory_order_relaxed) + 1;
        std::tie(call.accepted, call.completed) = Progress();
        writer->WriteCall(call);
    };
    try {
        auto pipeline = make(FrameCallKind::PipelineKey);
        pipeline.values = {state.stage, state.shaderHash, state.moduleId, state.waveSize,
                           state.hostSubgroupSize, state.lanePairs};
        recordCall(std::move(pipeline));

        auto descriptors = make(FrameCallKind::DescriptorState);
        descriptors.values = {state.descriptors.size()};
        for (const auto& descriptor : state.descriptors) {
            const auto count = std::min<std::uint32_t>(descriptor.count, 8u);
            for (std::uint32_t word = 0; word < count; ++word) {
                descriptors.context.push_back({
                    (static_cast<std::uint32_t>(descriptor.kind) << 28u) | (descriptor.index << 8u) | word,
                    descriptor.words[word],
                });
            }
        }
        recordCall(std::move(descriptors));

        auto resources = make(FrameCallKind::ResourceState);
        resources.values.push_back(state.ranges.size());
        for (const auto& range : state.ranges) {
            resources.values.push_back(range.address);
            resources.values.push_back(range.size);
        }
        recordCall(std::move(resources));

        auto sync = make(FrameCallKind::SyncState);
        sync.values = {state.stage, static_cast<std::uint64_t>(state.operation), state.shaderHash};
        recordCall(std::move(sync));

        // Indirect dispatch/draw inputs. The renderer supplies the source
        // address; a non-zero length may be supplied too. When it is not, the
        // recorder derives only the architectural minimum (three dwords for a
        // compute dispatch, four for a draw) and marks that it did so. Reading
        // the guest buffer from inside the renderer hook is not safe (it can
        // re-enter the command recorder), so the raw argument words are copied
        // only when the renderer already observed them. Otherwise the explicit
        // source range is recorded and the bytes stay in memory.bin.
        std::uint32_t argsBytes = state.argsBytes;
        std::uint32_t capturedWords = 0;
        std::uint32_t indirectFlags = state.indirectFlags;
        std::array<std::uint32_t, 5> argsWords{state.args[0], state.args[1], state.args[2], state.args[3], state.args[4]};
        if (state.argsAddress != 0) {
            indirectFlags |= FrameIndirectFlags::SourceAddress;
            if (argsBytes == 0) {
                if (state.operation == FrameCaptureHook::Operation::ComputeIndirect ||
                    state.operation == FrameCaptureHook::Operation::ComputeIndirectThreads) {
                    argsBytes = 3u * sizeof(std::uint32_t);
                } else if (state.operation == FrameCaptureHook::Operation::Draw) {
                    argsBytes = ((state.flags & 1u) != 0 ? 5u : 4u) * sizeof(std::uint32_t);
                }
                if (argsBytes != 0) indirectFlags |= FrameIndirectFlags::SourceBytesDerived;
            }
            if (argsWords[0] != 0 || argsWords[1] != 0 || argsWords[2] != 0 || argsWords[3] != 0) {
                capturedWords = (argsBytes + sizeof(std::uint32_t) - 1) / sizeof(std::uint32_t);
                capturedWords = std::min<std::uint32_t>(capturedWords, argsWords.size());
                indirectFlags |= FrameIndirectFlags::CapturedBytes;
            } else if (argsBytes != 0 && covers(state.argsAddress, argsBytes)) {
                indirectFlags |= FrameIndirectFlags::BytesInMemory;
            }
        }
        if (argsWords[0] != 0 || argsWords[1] != 0 || argsWords[2] != 0) indirectFlags |= FrameIndirectFlags::ResolvedShape;

        auto capture = make(FrameCallKind::ShaderCapture);
        capture.values = {
            static_cast<std::uint64_t>(state.operation), state.stage, state.shaderHash, state.moduleId,
            state.waveSize, state.hostSubgroupSize, state.lanePairs,
            state.groups[0], state.groups[1], state.groups[2],
            state.threads[0], state.threads[1], state.threads[2],
            state.dispatchThreads[0], state.dispatchThreads[1], state.dispatchThreads[2],
            state.argsAddress, argsWords[0], argsWords[1], argsWords[2], state.flags,
            state.descriptors.size(), state.ranges.size(), state.userData.size(),
            state.flattenedSrt.size(), state.shaderDataDwords,
            argsBytes, static_cast<std::uint64_t>(capturedWords), static_cast<std::uint64_t>(indirectFlags),
        };
        for (std::uint32_t word = 0; word < capturedWords; ++word) capture.values.push_back(argsWords[word]);
        for (const auto word : state.userData) capture.values.push_back(word);
        for (const auto word : state.flattenedSrt) capture.values.push_back(word);
        for (const auto& descriptor : state.descriptors) {
            const auto count = std::min<std::uint32_t>(descriptor.count, 8u);
            for (std::uint32_t word = 0; word < count; ++word) {
                capture.context.push_back({
                    (static_cast<std::uint32_t>(descriptor.kind) << 28u) | (descriptor.index << 8u) | word,
                    descriptor.words[word],
                });
            }
        }
        for (std::size_t index = 0; index < state.ranges.size(); ++index) {
            const auto& range = state.ranges[index];
            const std::uint32_t words[4] = {
                static_cast<std::uint32_t>(range.address),
                static_cast<std::uint32_t>(range.address >> 32u),
                static_cast<std::uint32_t>(range.size),
                static_cast<std::uint32_t>(range.size >> 32u),
            };
            for (std::uint32_t word = 0; word < 4; ++word) {
                capture.primitive.push_back({static_cast<std::uint32_t>(index * 4 + word), words[word]});
            }
        }
        const auto shaderOrdinal = record(std::move(capture));
        if (!watchedRanges.empty()) emitRangeAccess(state, shaderOrdinal);
    } catch (const std::exception& failure) {
        std::fprintf(stderr, "[frame-capture] host shader record dropped: %s\n", failure.what());
    }
}

void FrameRecorder::emitRangeAccess(const FrameCaptureHook::OperationState& state, std::uint64_t shaderOrdinal) {
    struct Candidate {
        std::uint64_t address;
        std::uint64_t bytes;
        std::uint32_t kind;
        std::uint32_t index;
        std::uint32_t access;
    };
    std::vector<Candidate> candidates;
    const auto descriptorFor = [&](std::uint32_t kind, std::uint32_t index) -> const FrameCaptureHook::Descriptor* {
        for (const auto& descriptor : state.descriptors) {
            if (static_cast<std::uint32_t>(descriptor.kind) == kind && descriptor.index == index) return &descriptor;
        }
        return nullptr;
    };
    for (std::size_t index = 0; index < state.ranges.size(); ++index) {
        const auto& range = state.ranges[index];
        const auto kind = range.descriptorKind != 0 ? range.descriptorKind
                                                    : static_cast<std::uint32_t>(FrameCaptureHook::DescriptorKind::Buffer);
        const auto descriptorIndex = range.descriptorKind != 0 ? range.descriptorIndex : static_cast<std::uint32_t>(index);
        const auto* descriptor = descriptorFor(kind, descriptorIndex);
        candidates.push_back({range.address, range.size, kind, descriptorIndex,
                              range.access != 0 ? range.access : (descriptor != nullptr ? descriptor->access : 0)});
    }
    for (const auto& descriptor : state.descriptors) {
        const auto guest = DescriptorGuestRange(descriptor);
        if (!guest.has_value()) continue;
        // Buffer descriptors duplicate state.ranges; only image descriptors
        // need the extra attribution path here.
        if (descriptor.kind != FrameCaptureHook::DescriptorKind::Image) continue;
        candidates.push_back({guest->first, guest->second,
                              static_cast<std::uint32_t>(descriptor.kind), descriptor.index, descriptor.access});
    }
    for (const auto& candidate : candidates) {
        const auto bytes = candidate.bytes;
        const bool imageWithUnknownExtent = candidate.kind == static_cast<std::uint32_t>(FrameCaptureHook::DescriptorKind::Image) && bytes == 0;
        auto overlaps = WatchedFrameCaptureOverlaps(candidate.address, imageWithUnknownExtent ? 1 : bytes, watchedRanges);
        if (imageWithUnknownExtent) {
            // An image descriptor gives a base address but not a trustworthy
            // guest extent here. Attribute the watched range that contains the
            // base address instead of inventing an image size.
            for (const auto& range : watchedRanges) {
                if (candidate.address >= range.address && candidate.address < range.address + range.bytes) {
                    overlaps = {FrameCaptureRange{candidate.address, range.address + range.bytes - candidate.address}};
                    break;
                }
            }
        }
        for (const auto& overlap : overlaps) {
            const auto direction = [&]() {
                if ((candidate.access & 2u) != 0) {
                    return (candidate.access & 1u) != 0 ? FrameRangeDirection::ReadWrite : FrameRangeDirection::Producer;
                }
                if ((candidate.access & 1u) != 0) return FrameRangeDirection::Consumer;
                return FrameRangeDirection::Unknown;
            }();
            auto call = make(FrameCallKind::RangeAccess);
            call.address = overlap.address;
            call.size = overlap.bytes;
            std::uint64_t flags = FrameRangeAccessFlags::Watched;
            if (direction != FrameRangeDirection::Unknown) flags |= FrameRangeAccessFlags::Supplied;
            else flags |= FrameRangeAccessFlags::Inferred;
            if (candidate.kind == static_cast<std::uint32_t>(FrameCaptureHook::DescriptorKind::Image)) {
                flags |= FrameRangeAccessFlags::Image;
            } else if (candidate.kind == static_cast<std::uint32_t>(FrameCaptureHook::DescriptorKind::Buffer)) {
                flags |= FrameRangeAccessFlags::Buffer;
            }
            if (descriptorFor(candidate.kind, candidate.index) != nullptr) flags |= FrameRangeAccessFlags::Descriptor;
            call.flags = static_cast<std::uint32_t>(flags);
            call.values = {state.shaderHash, state.moduleId, static_cast<std::uint64_t>(state.operation),
                           state.stage, candidate.kind, candidate.index, overlap.address, overlap.bytes,
                           static_cast<std::uint64_t>(direction), flags, shaderOrdinal};
            if (direction == FrameRangeDirection::Unknown && pendingRangeAccess.size() < 4096) {
                pendingRangeAccess.push_back({call});
            }
            record(std::move(call));
        }
    }
}

void FrameRecorder::resolvePendingRangeAccess(std::span<const std::pair<std::uint64_t, std::uint64_t>> changed) {
    if (pendingRangeAccess.empty()) return;
    auto pending = std::move(pendingRangeAccess);
    pendingRangeAccess.clear();
    std::vector<bool> used(changed.size(), false);
    for (auto& item : pending) {
        auto& call = item.call;
        if (call.values.size() < 11) continue;
        const auto address = call.values[6];
        const auto bytes = call.values[7];
        const auto end = address + bytes;
        bool written = false;
        for (std::size_t index = 0; index < changed.size(); ++index) {
            const auto& [changedAddress, changedBytes] = changed[index];
            if (used[index] || changedAddress >= end || address >= changedAddress + changedBytes) continue;
            used[index] = true;
            written = true;
        }
        const auto direction = written ? FrameRangeDirection::Producer : FrameRangeDirection::Consumer;
        auto observed = call;
        observed.values[8] = static_cast<std::uint64_t>(direction);
        auto flags = static_cast<std::uint32_t>(observed.values[9]);
        flags |= FrameRangeAccessFlags::Inferred |
                 (written ? FrameRangeAccessFlags::ObservedWrite : FrameRangeAccessFlags::ObservedRead);
        observed.values[9] = flags;
        observed.flags = flags;
        write(std::move(observed));
    }
}

std::uint64_t FrameRecorder::record(FrameCall call, const std::function<void()>& accept) {
    std::lock_guard lock(mutex);
    if (accept) accept();
    try {
        if (state == State::Waiting) prologue.push_back(std::move(call));
        if (state == State::Recording) {
            flushSparseLocked();
            if (!snapshotMemory && call.kind != FrameCallKind::RegisterVideoOutput &&
                call.kind != FrameCallKind::UnregisterVideoOutput) {
                emitMemory(false);
            }
            const auto assigned = write(std::move(call));
            if (!snapshotMemory) maybeStopAtDurationLocked();
            return assigned;
        }
    } catch (const std::exception& failure) {
        stop(failure.what());
    }
    return 0;
}

void FrameRecorder::handOff(FrameCall call, const std::function<bool()>& accept) {
    if (samplerOnly) {
        accept();
        return;
    }
    std::unique_lock lock(mutex);
    if (state != State::Recording) {
        const bool waiting = state == State::Waiting;
        if (waiting) ++unrecordedAccepts;
        lock.unlock();
        bool flipped = false;
        try {
            flipped = accept();
        } catch (...) {
            if (waiting) {
                lock.lock();
                --unrecordedAccepts;
            }
            throw;
        }
        if (waiting) {
            lock.lock();
            --unrecordedAccepts;
            if (flipped) frameBoundaryLocked();
        }
        return;
    }
    try {
        flushSparseLocked();
        if (!snapshotMemory) emitMemory(false);
        write(std::move(call));
    } catch (const std::exception& failure) {
        stop(failure.what());
    }
    bool flipped = false;
    try {
        flipped = accept();
    } catch (...) {
        stop("the recorded call was not accepted");
        throw;
    }
    if (flipped) frameBoundaryLocked();
    if (!snapshotMemory) maybeStopAtDurationLocked();
}

void FrameRecorder::frameBoundaryLocked() {
    try {
        if (state == State::Done) return;
        ++boundaries;
        if (state == State::Recording) {
            if (++recordedFrames == frames) finish();
            return;
        }
        if (!shouldStartLocked(FrameCaptureStartEvent::Flip)) return;
        if (snapshotMemory || unrecordedAccepts == 0) start();
    } catch (const std::exception& failure) {
        stop(failure.what());
    }
}

void FrameRecorder::start() {
    std::optional<SettledHold> hold;
    bool settled = true;
    if (!snapshotMemory) {
        hold.emplace(true);
        settled = hold->held;
    }
    const auto [accepted, completed] = Progress();
    if (!settled || (!snapshotMemory && accepted != completed)) {
        if (++attempts == 600) stop("the GPU did not go idle at any requested frame boundary");
        return;
    }
    std::filesystem::create_directories(directory);
    for (const auto file : {FrameCaptureWriter::CallsName, FrameCaptureWriter::MemoryName, FrameCaptureWriter::HeaderName}) {
        if (std::filesystem::exists(directory / file)) throw std::runtime_error("the capture directory already contains a capture");
    }
    checkDisk();
    memoryStale = false;
    remaps = 0;
    references.clear();
    deviceIdentity = FrameCaptureHook::GetDeviceIdentity();
    allocationGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    ranges.clear();
    collectRanges(ranges);
    mappingFingerprint = Fingerprint(ranges);
    startedAtMs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - origin).count());
    writer = std::make_unique<FrameCaptureWriter>(directory);
    std::fprintf(stderr, "[frame-capture] start: snapshot=%d onlyWatched=%d ranges=%zu\n",
                 snapshotMemory ? 1 : 0, onlyWatched ? 1 : 0, ranges.size());
    // Mark the capture live before the first snapshot so a watched range that
    // is not mapped yet is recorded as explicitly unreadable instead of
    // aborting the capture before it starts.
    hostCapture.store(true, std::memory_order_release);
    emitMemory(true);
    std::fprintf(stderr, "[frame-capture] start: initial snapshot done, unreadable=%llu\n",
                 static_cast<unsigned long long>(unreadableBytes));
    writingPrologue = true;
    for (auto& call : prologue) write(std::move(call));
    writingPrologue = false;
    prologue.clear();
    writer->Flush();
    if (initialTessellationRing) {
        write(std::move(*initialTessellationRing));
        initialTessellationRing.reset();
    }
    for (const auto token : FrameCapturePendingEopTokens()) {
        const auto reservation = reservations.find(token);
        if (reservation == reservations.end()) throw std::runtime_error("a pending EOP flip was reserved before recording began");
        write(std::move(reservation->second));
    }
    reservations.clear();
    auto begin = make(FrameCallKind::FrameStart);
    startBoundary = boundaries;
    begin.values = {startBoundary};
    write(std::move(begin));
    // Record the guest ranges that are already bound at the start of the
    // capture as explicit guest-range bind records (RendererObserved clear).
    // Later bind/unbind events come from the guest-mirror binder and set
    // RendererObserved through SparseBind().
    for (const auto& range : ranges) {
        if (range.kind == FrameRangeKind::Host) continue;
        FrameCaptureHook::SparseBindState state;
        state.resource = FrameCaptureHook::SparseResourceKind::GuestRange;
        state.address = range.address;
        state.bytes = range.bytes;
        state.pageSize = PageBytes;
        state.bindingId = allocationGeneration;
        state.bind = true;
        state.rendererObserved = false;
        writeSparseBind(state);
    }
    {
        std::lock_guard lock(displayMutex);
        displayBuffers.clear();
        collectDisplay = true;
    }
    state = State::Recording;
    hostCapture.store(true, std::memory_order_release);
    FrameCaptureHook::SetSink(&FrameRecorder::HostCaptureThunk);
    FrameCaptureHook::SetSparseSink(&FrameRecorder::SparseBindThunk);
    std::fprintf(stderr, "[frame-capture] started at frame boundary %llu (%s trigger)\n",
                 static_cast<unsigned long long>(startBoundary), FrameCaptureStartReasonName(startReason));
}

void FrameRecorder::finish() {
    if (!snapshotMemory && !WaitForIdle()) {
        throw std::runtime_error("the GPU did not go idle after the last frame");
    }
    if (snapshotMemory) {
        try {
            snapshotRanges(memoryGroups + 1);
        } catch (const std::exception& failure) {
            memoryStale = true;
            std::fprintf(stderr, "[frame-capture] final snapshot failed: %s\n", failure.what());
        }
    }
    deviceIdentity = FrameCaptureHook::GetDeviceIdentity();
    if (!memoryStale && allocationGeneration != GuestAllocations::GuestAllocationsGeneration_nid_postfix()) {
        if (!MappingsChanged()) {
            allocationGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        } else {
            handleGuestRemap();
        }
    }
    hostCapture.store(false, std::memory_order_release);
    FrameCaptureHook::SetSink(nullptr);
    FrameCaptureHook::SetSparseSink(nullptr);
    // finish() runs from frameBoundaryLocked() with the recorder mutex held.
    flushSparseLocked();
    auto end = make(FrameCallKind::End);
    write(std::move(end));
    std::map<std::uint64_t, DisplayBuffer> presented;
    {
        std::lock_guard lock(displayMutex);
        collectDisplay = false;
        presented.swap(displayBuffers);
    }
    references.clear();
    std::uint64_t index = 0;
    for (const auto& [address, buffer] : presented) {
        checkDisk();
        if (!covers(address, AgcDriverDisplayBufferSize_nid_postfix(buffer))) {
            throw std::runtime_error("a presented display buffer is outside captured memory");
        }
        const auto pixels = ReadDisplayBuffer(buffer);
        if (pixels.empty() || pixels.size() % 4 != 0 ||
            pixels.size() / 4 != static_cast<std::uint64_t>(buffer.width) * buffer.height) {
            throw std::runtime_error("a display buffer produced an incomplete reference image");
        }
        references.push_back({index, address, buffer.width, buffer.height, pixels.size(), FrameContentHash(pixels)});
        writer->WriteReference(index, address, pixels);
        auto call = make(FrameCallKind::DisplayBuffer);
        call.address = address;
        call.values = {index++, buffer.pixelFormat, buffer.width, buffer.height, buffer.tilingMode,
                       buffer.pitchInPixel, buffer.dccAddress, buffer.dccClearColor, buffer.alignment};
        write(std::move(call));
    }
    std::uintptr_t arenaBase = 0;
    std::size_t arenaBytes = 0;
    GuestArena::GuestArenaRange_nid_postfix(&arenaBase, &arenaBytes);
    const auto dirty = APS5_TRACE_DIRTY != 0;
    const auto identity = ConvertIdentity(deviceIdentity);
    std::string referenceJson;
    for (const auto& reference : references) {
        char entry[256];
        std::snprintf(entry, sizeof(entry),
                      "%s{\"index\":%llu,\"address\":%llu,\"width\":%u,\"height\":%u,\"bytes\":%llu,\"hash\":\"%016llx\"}",
                      referenceJson.empty() ? "" : ",", static_cast<unsigned long long>(reference.index),
                      static_cast<unsigned long long>(reference.address), reference.width, reference.height,
                      static_cast<unsigned long long>(reference.bytes), static_cast<unsigned long long>(reference.hash));
        referenceJson += entry;
    }
    const auto identityJson = identity.available ? "{" + FrameDeviceIdentityJson(identity) + "}" : "null";
    std::string rangeJson;
    for (const auto& range : watchedRanges) {
        char entry[128];
        std::snprintf(entry, sizeof(entry), "%s{\"address\":%llu,\"bytes\":%llu}",
                      rangeJson.empty() ? "" : ",", static_cast<unsigned long long>(range.address),
                      static_cast<unsigned long long>(range.bytes));
        rangeJson += entry;
    }
    const auto header = std::string("{\"magic\":\"aps5-frame-capture 1\"") +
        ",\"calls_format\":4" +
        ",\"commit\":" + JsonString(APS5_TRACE_COMMIT) +
        ",\"dirty\":" + (dirty ? "true" : "false") +
        ",\"stamps\":{\"commit\":" + JsonString(APS5_TRACE_COMMIT) + ",\"dirty\":" + (dirty ? "true" : "false") + "}" +
        ",\"source\":\"live\"" +
        ",\"device\":" + JsonString(FrameDeviceIdentityDisplayName(identity)) +
        ",\"device_identity\":" + identityJson +
        ",\"settings\":{" + CaptureSettings() + "}" +
        ",\"expected\":{\"references\":[" + referenceJson + "]}" +
        ",\"capture_ranges\":[" + rangeJson + "]" +
        ",\"start_reason\":" + JsonString(FrameCaptureStartReasonName(startReason)) +
        ",\"out_of_band\":" + (startReason == FrameCaptureStartReason::Present ? "true" : "false") +
        ",\"after_ms\":" + std::to_string(triggerConfig.afterMs) +
        ",\"duration_ms\":" + std::to_string(durationMs) +
        ",\"started_at_ms\":" + std::to_string(startedAtMs) +
        ",\"remaps\":" + std::to_string(remaps) +
        ",\"memory_complete\":" + (memoryStale ? "false" : "true") +
        ",\"arena_base\":" + std::to_string(arenaBase) +
        ",\"arena_bytes\":" + std::to_string(arenaBytes) +
        ",\"start_boundary\":" + std::to_string(startBoundary) +
        ",\"frames\":" + std::to_string(recordedFrames) +
        ",\"calls\":" + std::to_string(ordinal.load()) +
        ",\"memory_groups\":" + std::to_string(memoryGroups) +
        ",\"unreadable_bytes\":" + std::to_string(unreadableBytes) + "}\n";
    {
        std::lock_guard hostLock(hostMutex);
        try {
            writer->Finish(header);
        } catch (...) {
            std::error_code error;
            std::filesystem::remove(directory / FrameCaptureWriter::HeaderName, error);
            throw;
        }
        writer.reset();
    }
    ranges.clear();
    pendingRangeAccess.clear();
    state = State::Done;
    StopFrameCaptureSerials();
    done.store(true, std::memory_order_release);
    std::fprintf(stderr, "[frame-capture] recorded %llu frames (%llu guest remaps)\n",
                 static_cast<unsigned long long>(recordedFrames), static_cast<unsigned long long>(remaps));
}

void FrameRecorder::snapshotRanges(std::uint64_t group) {
    std::vector<std::byte> bytes;
    for (auto& range : ranges) {
        writer->WriteRange(range.address, range.bytes, range.kind, range.protection, range.access, group);
        range.hashes.clear();
        for (std::uint64_t offset = 0; offset < range.bytes;) {
            checkDisk();
            bytes.resize(static_cast<std::size_t>(std::min<std::uint64_t>(FrameCaptureWriter::ChunkBytes, range.bytes - offset)));
            std::size_t captured = 0;
            const bool ok = snapshotMemory
                                ? ReadFrameCaptureMemoryGpu(range.address + offset, bytes, &captured)
                                : ReadFrameCaptureMemory(range.address + offset, bytes);
            if (!ok || (snapshotMemory && captured == 0)) {
                if (!hostCapture.load(std::memory_order_acquire)) throw UnsupportedRange(range.address + offset);
                const auto pages = (bytes.size() + PageBytes - 1) / PageBytes;
                for (std::size_t skipped = 0; skipped < pages; ++skipped) range.hashes.push_back(~std::uint64_t{0});
                unreadableBytes += bytes.size();
                offset += bytes.size();
                continue;
            }
            const auto stored = snapshotMemory ? std::min<std::size_t>(captured, bytes.size()) : bytes.size();
            writer->WriteSnapshot(group, range.address + offset, std::span<const std::byte>(bytes.data(), stored));
            for (std::size_t inChunk = 0; inChunk < stored; inChunk += PageBytes) {
                const auto data = std::span<const std::byte>(bytes.data() + inChunk, std::min(PageBytes, stored - inChunk));
                range.hashes.push_back(Hash(data));
            }
            if (snapshotMemory && stored < bytes.size()) {
                const auto missing = bytes.size() - stored;
                const auto pages = (missing + PageBytes - 1) / PageBytes;
                for (std::size_t skipped = 0; skipped < pages; ++skipped) range.hashes.push_back(~std::uint64_t{0});
                unreadableBytes += missing;
            }
            offset += bytes.size();
        }
    }
    writer->Flush();
}

void FrameRecorder::handleGuestRemap() {
    const auto previousGeneration = allocationGeneration;
    const auto previousGroups = memoryGroups;
    const auto previousRanges = ranges;
    const auto nextGroup = memoryGroups + 1;
    std::vector<Range> nextRanges;
    try {
        collectRanges(nextRanges);
        ranges = std::move(nextRanges);
        // Snapshot the new backing before writing any boundary marker. If the
        // snapshot fails the capture is marked incomplete and no remap marker
        // is left behind describing a snapshot that does not exist.
        snapshotRanges(nextGroup);
    } catch (const std::exception& failure) {
        ranges = previousRanges;
        memoryStale = true;
        std::fprintf(stderr, "[frame-capture] guest mappings changed but could not be snapshotted: %s\n", failure.what());
        return;
    }
    ++remaps;
    // Mark the old virtual pages unbound before replacing the snapshot. The
    // renderer did not call the sparse hook, so these records set
    // RendererObserved clear and identify the ranges as guest allocations.
    for (const auto& range : previousRanges) {
        if (range.kind == FrameRangeKind::Host) continue;
        FrameCaptureHook::SparseBindState state;
        state.resource = FrameCaptureHook::SparseResourceKind::GuestRange;
        state.address = range.address;
        state.bytes = range.bytes;
        state.pageSize = PageBytes;
        state.bindingId = previousGeneration;
        state.bind = false;
        state.rendererObserved = false;
        writeSparseBind(state);
    }
    FrameCaptureHook::SparseBindState marker;
    marker.resource = FrameCaptureHook::SparseResourceKind::GuestRange;
    marker.pageSize = PageBytes;
    marker.bindingId = previousGeneration;
    marker.bind = false;
    marker.rendererObserved = false;
    marker.flags = static_cast<std::uint32_t>(FrameSparseBindFlags::RemapBoundary);
    writeSparseBind(marker, previousGroups);
    allocationGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    mappingFingerprint = Fingerprint(ranges);
    ++memoryGroups;
    // The new backing is reachable through the just-written snapshot group.
    for (const auto& range : ranges) {
        if (range.kind == FrameRangeKind::Host) continue;
        FrameCaptureHook::SparseBindState state;
        state.resource = FrameCaptureHook::SparseResourceKind::GuestRange;
        state.address = range.address;
        state.bytes = range.bytes;
        state.pageSize = PageBytes;
        state.bindingId = allocationGeneration;
        state.bind = true;
        state.rendererObserved = false;
        writeSparseBind(state);
    }
    auto call = make(FrameCallKind::Memory);
    call.flags = static_cast<std::uint32_t>(FrameMemoryFlags::RemapSnapshot);
    call.values = {memoryGroups, 0};
    write(std::move(call));
    std::fprintf(stderr, "[frame-capture] guest mappings changed; wrote remap snapshot group %llu\n",
                 static_cast<unsigned long long>(memoryGroups));
}

void FrameRecorder::emitMemory(bool snapshot) {
    if (memoryStale) return;
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    if (allocationGeneration != generation) {
        if (!hostCapture.load(std::memory_order_acquire)) {
            throw std::runtime_error("guest memory mappings changed during capture");
        }
        if (!MappingsChanged()) {
            // The generation advanced but the collected range set is unchanged
            // (for example a protection-only mutation). Do not manufacture a
            // remap boundary.
            allocationGeneration = generation;
        } else {
            handleGuestRemap();
            return;
        }
    }
    if (snapshot) {
        snapshotRanges(0);
        return;
    }
    std::optional<SettledHold> hold;
    hold.emplace(false);
    if (!hold->held) throw std::runtime_error("the GPU did not settle before a memory delta");
    const auto [accepted, completed] = Progress();
    if (accepted != completed) throw std::runtime_error("a submission was parked on guest memory during capture");
    bool changed = false;
    const auto group = memoryGroups + 1;
    std::vector<std::byte> bytes;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> changedPages;
    for (auto& range : ranges) {
        std::size_t page = 0;
        for (std::uint64_t offset = 0; offset < range.bytes;) {
            checkDisk();
            bytes.resize(static_cast<std::size_t>(std::min<std::uint64_t>(FrameCaptureWriter::ChunkBytes, range.bytes - offset)));
            if (!ReadFrameCaptureMemory(range.address + offset, bytes)) {
                if (!hostCapture.load(std::memory_order_acquire)) throw UnsupportedRange(range.address + offset);
                const auto pages = (bytes.size() + PageBytes - 1) / PageBytes;
                page += pages;
                unreadableBytes += bytes.size();
                offset += bytes.size();
                continue;
            }
            for (std::size_t inChunk = 0; inChunk < bytes.size(); inChunk += PageBytes, ++page) {
                const auto data = std::span<const std::byte>(bytes).subspan(inChunk, std::min(PageBytes, bytes.size() - inChunk));
                const auto hash = Hash(data);
                if (range.hashes[page] != hash) {
                    writer->WriteDelta(group, completed, range.address + offset + inChunk, data);
                    range.hashes[page] = hash;
                    changed = true;
                    changedPages.emplace_back(range.address + offset + inChunk, data.size());
                }
            }
            offset += bytes.size();
        }
    }
    if (changed) {
        ++memoryGroups;
        auto call = make(FrameCallKind::Memory);
        call.values = {group, 0};
        write(std::move(call));
    }
    resolvePendingRangeAccess(changedPages);
    if (!memoryStale && allocationGeneration != GuestAllocations::GuestAllocationsGeneration_nid_postfix()) {
        if (!hostCapture.load(std::memory_order_acquire)) {
            throw std::runtime_error("guest memory mappings changed while reading the capture");
        }
        if (MappingsChanged()) {
            handleGuestRemap();
        } else {
            allocationGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        }
    }
}

void FrameRecorder::collectRanges(std::vector<Range>& target) {
    if (onlyWatched && !watchedRanges.empty()) {
        for (const auto& range : watchedRanges) {
            if (range.bytes == 0) continue;
            target.push_back({range.address, range.bytes, FrameRangeKind::Watched, 0x04,
                              FrameRangeAccess::Readable | FrameRangeAccess::Writable | FrameRangeAccess::Gpu, {}});
        }
        std::ranges::sort(target, {}, &Range::address);
        if (target.empty()) throw std::runtime_error("frame capture: no watched ranges to capture");
        return;
    }
    std::uintptr_t arenaBase = 0;
    std::size_t arenaBytes = 0;
    GuestArena::GuestArenaRange_nid_postfix(&arenaBase, &arenaBytes);
    if (arenaBytes == 0) throw std::runtime_error("the guest arena is not reserved");
#ifdef __linux__
    int guestFile = -1;
    int directFile = -1;
    struct stat guestFileInfo{};
    const bool guestFileKnown = DirectMemoryViewFiles_nid_no_patch(&guestFile, &directFile);
    if (guestFileKnown && (guestFile < 0 || fstat(guestFile, &guestFileInfo) != 0 || guestFileInfo.st_ino == 0)) {
        throw std::runtime_error("frame capture: cannot identify the guest memory file");
    }
#endif
    for (const auto& allocation : GuestAllocations::GuestAllocationsAcquireAll_nid_postfix()) {
        if (IsFrameCaptureDriverMemory(allocation->address, allocation->bytes)) continue;
        if (!allocation->readable) {
            if (allocation->gpu) throw UnsupportedRange(allocation->address);
            continue;
        }
        const auto first = allocation->address;
        const auto end = first + allocation->bytes;
        const auto access = FrameRangeAccess::Readable | (allocation->writable ? FrameRangeAccess::Writable : 0u) |
                            (allocation->gpu ? FrameRangeAccess::Gpu : 0u);
        const bool host = first < arenaBase || end > arenaBase + arenaBytes;
        if (host && allocation->gpu) throw UnsupportedRange(first);
        const auto add = [&](std::uint64_t begin, std::uint64_t stop, std::uint32_t protection, FrameRangeKind kind) {
            if (begin < stop) target.push_back({begin, stop - begin, host ? FrameRangeKind::Host : kind, protection, access, {}});
        };
#ifdef _WIN32
        for (auto address = first; address < end;) {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == 0) {
                throw UnsupportedRange(address);
            }
            const auto stop = std::min(end, Address(info.BaseAddress) + info.RegionSize);
            if (stop <= address) throw UnsupportedRange(address);
            if (info.State == MEM_COMMIT) {
                if (!host && info.Type == MEM_MAPPED) CheckSharedRange(address, stop);
                add(address, stop, info.Protect, info.Type == MEM_PRIVATE ? FrameRangeKind::Unwatched : FrameRangeKind::Section);
            } else if (allocation->gpu) {
                throw UnsupportedRange(address);
            }
            address = stop;
        }
#elif defined(__linux__)
        HostMapping::Walk(first, end, "frame capture", [&](const HostMapping::Mapping& mapping) {
            const auto begin = std::max<std::uint64_t>(first, mapping.start);
            const auto stop = std::min<std::uint64_t>(end, mapping.end);
            const bool guestFileMapping = !host && guestFileKnown && mapping.offset == mapping.start &&
                HostMapping::MapsFile(mapping, guestFileInfo);
            if (!host && mapping.shared && !guestFileMapping) CheckSharedRange(begin, stop);
            const auto protection = mapping.executable ? (mapping.writable ? 0x40u : 0x20u) :
                (mapping.writable ? 0x04u : 0x02u);
            add(begin, stop, protection, guestFileMapping ? FrameRangeKind::Unwatched :
                mapping.shared || mapping.inode != 0 ? FrameRangeKind::Section : FrameRangeKind::Unwatched);
        });
#else
        throw std::runtime_error("frame capture requires Windows or Linux");
#endif
    }
    if (target.empty()) throw std::runtime_error("no committed guest ranges to capture");
    std::ranges::sort(target, {}, &Range::address);
    if (!watchedRanges.empty()) {
        std::vector<FrameCaptureRange> covered;
        covered.reserve(target.size());
        for (const auto& range : target) covered.push_back({range.address, range.bytes});
        std::vector<FrameCaptureRange> uncovered;
        AppendUncoveredFrameCaptureRanges(watchedRanges, covered, uncovered);
        for (const auto& range : uncovered) {
            target.push_back({range.address, range.bytes, FrameRangeKind::Watched, 0x04,
                              FrameRangeAccess::Readable | FrameRangeAccess::Writable | FrameRangeAccess::Gpu, {}});
        }
        std::ranges::sort(target, {}, &Range::address);
    }
}

bool FrameRecorder::covers(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0 || address > std::numeric_limits<std::uint64_t>::max() - bytes) return false;
    const auto end = address + bytes;
    for (const auto& range : ranges) {
        if (range.address > address) break;
        address = std::max(address, range.address + range.bytes);
        if (address >= end) return true;
    }
    return false;
}

void FrameRecorder::checkDisk() const {
    if (std::filesystem::space(directory).available < MinimumFreeBytes) {
        throw std::runtime_error("the capture volume is below its free-space reserve");
    }
}

void FrameRecorder::stop(const char* reason) noexcept {
    std::fprintf(stderr, "[frame-capture] stopped: %s\n", reason);
    {
        std::lock_guard lock(displayMutex);
        collectDisplay = false;
        displayBuffers.clear();
    }
    hostCapture.store(false, std::memory_order_release);
    FrameCaptureHook::SetSink(nullptr);
    FrameCaptureHook::SetSparseSink(nullptr);
    ranges.clear();
    prologue.clear();
    reservations.clear();
    pendingRangeAccess.clear();
    {
        std::lock_guard sparseLock(sparseMutex);
        pendingSparse.clear();
    }
    {
        std::lock_guard hostLock(hostMutex);
        writer.reset();
    }
    state = State::Done;
    StopFrameCaptureSerials();
    done.store(true, std::memory_order_release);
}

}
