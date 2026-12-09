#include "prx/libSceAgcDriver/Execution/include/FrameCapture.hpp"
#include "prx/libSceAgcDriver/Execution/include/FrameCaptureHook.hpp"
#include "prx/libSceAgcDriver/Execution/include/FrameCaptureTrigger.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace {

void check(bool condition, const std::string& message) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s\n", message.c_str());
        std::exit(1);
    }
}

template <typename TFunction>
void checkThrows(TFunction&& function, const std::string& message) {
    try {
        function();
    } catch (const std::runtime_error&) {
        return;
    }
    check(false, message);
}

using AgcDriver::FrameCall;
using AgcDriver::FrameCallKind;
using AgcDriver::FrameCaptureRange;
using AgcDriver::FrameCaptureStartEvent;
using AgcDriver::FrameCaptureStartReason;
using AgcDriver::FrameCaptureTriggerConfig;
using AgcDriver::FrameCaptureTriggerState;
using AgcDriver::FrameRangeAccessFlags;
using AgcDriver::FrameRangeDirection;
using AgcDriver::FrameRegisterSpace;

constexpr std::string_view InitialRanges =
    "0xfbd7e10000+0x100000;0xfbd7f00000+0x20000;0xfbd7f10000+0x20000;"
    "0xfbd7f20000+0x20000;0x106c1ff000+0x180000;0x106c180000+0x40000";

void testRangeParsing() {
    const auto ranges = AgcDriver::ParseFrameCaptureRanges(InitialRanges);
    check(ranges.size() == 6, "the initial targeted range list did not parse into six ranges");
    check(ranges[0].address == 0xfbd7e10000ull && ranges[0].bytes == 0x100000, "the count-image range changed");
    check(ranges[4].address == 0x106c1ff000ull && ranges[4].bytes == 0x180000, "the front-end ring range changed");
    check(AgcDriver::ParseFrameCaptureRanges("").empty(), "an empty range list was not empty");
    check(AgcDriver::ParseFrameCaptureRanges(" ; ").empty(), "a blank range list was not empty");
    checkThrows([] { AgcDriver::ParseFrameCaptureRanges("0x1000"); }, "a range without +size was accepted");
    checkThrows([] { AgcDriver::ParseFrameCaptureRanges("0x1000+0"); }, "a zero-sized range was accepted");
    checkThrows([] { AgcDriver::ParseFrameCaptureRanges("0xffffffffffffffff+2"); }, "an overflowing range was accepted");
    checkThrows([] { AgcDriver::ParseFrameCaptureRanges("nope+4"); }, "a non-numeric range was accepted");
    // Adjacent entries stay as written; matching merges them.
    const auto adjacent = AgcDriver::ParseFrameCaptureRanges("0x1000+0x100;0x1100+0x100");
    check(adjacent.size() == 2, "adjacent ranges were merged by the parser");
    const auto adjacentOverlap = AgcDriver::WatchedFrameCaptureOverlaps(0x1000, 0x200, adjacent);
    check(adjacentOverlap.size() == 1 && adjacentOverlap[0].address == 0x1000 && adjacentOverlap[0].bytes == 0x200,
          "adjacent ranges did not merge for matching");
}

void testRangeMatching() {
    const std::array<FrameCaptureRange, 2> watched{FrameCaptureRange{0x1000, 0x1000}, FrameCaptureRange{0x3000, 0x1000}};
    const auto overlap = AgcDriver::WatchedFrameCaptureOverlaps(0x1800, 0x1000, watched);
    check(overlap.size() == 1 && overlap[0].address == 0x1800 && overlap[0].bytes == 0x800,
          "a partial watched overlap was not clipped");
    const auto split = AgcDriver::WatchedFrameCaptureOverlaps(0x800, 0x3800, watched);
    check(split.size() == 2 && split[0].address == 0x1000 && split[0].bytes == 0x1000 &&
              split[1].address == 0x3000 && split[1].bytes == 0x1000,
          "a range spanning two watched ranges did not return both overlaps");
    check(AgcDriver::WatchedFrameCaptureOverlaps(0x4000, 0x1000, watched).empty(),
          "a range outside the watched set was matched");
    std::vector<FrameCaptureRange> uncovered;
    const std::array<FrameCaptureRange, 2> covered{FrameCaptureRange{0x1000, 0x400}, FrameCaptureRange{0x1800, 0x400}};
    const std::array<FrameCaptureRange, 1> explicitRanges{FrameCaptureRange{0x1000, 0x1000}};
    AgcDriver::AppendUncoveredFrameCaptureRanges(explicitRanges, covered, uncovered);
    check(uncovered.size() == 2 && uncovered[0].address == 0x1400 && uncovered[0].bytes == 0x400 &&
              uncovered[1].address == 0x1c00 && uncovered[1].bytes == 0x400,
          "uncovered explicit-range gaps were not computed");
}

void testTrigger() {
    FrameCaptureTriggerConfig config;
    config.atFlip = 1;
    FrameCaptureTriggerState state;

    state.event = FrameCaptureStartEvent::Submit;
    check(AgcDriver::EvaluateFrameCaptureTrigger(config, state) == FrameCaptureStartReason::None,
          "a first submit started a flip-triggered capture");

    state.event = FrameCaptureStartEvent::Flip;
    state.boundaries = 0;
    check(AgcDriver::EvaluateFrameCaptureTrigger(config, state) == FrameCaptureStartReason::None,
          "a flip before the requested boundary started the capture");
    state.boundaries = 1;
    check(AgcDriver::EvaluateFrameCaptureTrigger(config, state) == FrameCaptureStartReason::Flip,
          "the requested flip boundary did not start the capture");

    config.atPresent = true;
    state.event = FrameCaptureStartEvent::Present;
    check(AgcDriver::EvaluateFrameCaptureTrigger(config, state) == FrameCaptureStartReason::Present,
          "an out-of-band present did not start the capture");

    config.atPresent = false;
    config.atFlip = 0;
    state.event = FrameCaptureStartEvent::Submit;
    check(AgcDriver::EvaluateFrameCaptureTrigger(config, state) == FrameCaptureStartReason::Submit,
          "AT_FLIP=0 did not start at the first submit");
    state.event = FrameCaptureStartEvent::Present;
    check(AgcDriver::EvaluateFrameCaptureTrigger(config, state) == FrameCaptureStartReason::None,
          "AT_FLIP=0 also started at a present instead of only at submit");

    config.atFlip = 1;
    config.afterMs = 100;
    config.atPresent = true;
    state.event = FrameCaptureStartEvent::Present;
    state.elapsedMs = 99;
    check(AgcDriver::EvaluateFrameCaptureTrigger(config, state) == FrameCaptureStartReason::None,
          "the time threshold did not gate an earlier present");
    state.elapsedMs = 100;
    check(AgcDriver::EvaluateFrameCaptureTrigger(config, state) == FrameCaptureStartReason::Timer,
          "the time trigger did not fire at its threshold");
    config.atPresent = false;

    config.triggerFile = true;
    state.triggerFileSeen = false;
    state.event = FrameCaptureStartEvent::Present;
    check(AgcDriver::EvaluateFrameCaptureTrigger(config, state) == FrameCaptureStartReason::None,
          "the trigger file started the capture before it appeared");
    state.triggerFileSeen = true;
    state.triggerFrames = 3;
    config.frames = 10;
    check(AgcDriver::EvaluateFrameCaptureTrigger(config, state) == FrameCaptureStartReason::TriggerFile &&
              config.frames == 3,
          "the trigger file did not start or override the frame count");
}

void testFsrRegisters() {
    check(AgcDriver::FrameRegisterIsFsr(FrameRegisterSpace::Context, 0xF0),
          "PA_SC_FSR_ENABLE was not classified as FSR state");
    check(AgcDriver::FrameRegisterIsFsrWindow(FrameRegisterSpace::Uconfig, 0x2BC) &&
              AgcDriver::FrameRegisterIsFsrWindow(FrameRegisterSpace::Uconfig, 0x2BD),
          "FSR_WINDOW_LEFT/RIGHT were not classified as the FSR window");
    check(!AgcDriver::FrameRegisterIsFsr(FrameRegisterSpace::Uconfig, 0x2BE),
          "an unrelated uconfig register was classified as FSR state");
    check(!AgcDriver::FrameRegisterIsFsrWindow(FrameRegisterSpace::Context, 0x2BC),
          "a context register was classified as the FSR window");
}

FrameCall makeCall(FrameCallKind kind, std::uint64_t ordinal) {
    FrameCall call;
    call.kind = kind;
    call.ordinal = ordinal;
    return call;
}

void testSyntheticProducerConsumerCapture(const std::filesystem::path& root) {
    const auto source = root / "producer-consumer";
    constexpr std::uint64_t CountImage = 0xfbd7e10000ull;
    constexpr std::uint64_t CountImageBytes = 0x100000;
    constexpr std::uint64_t FrontEndRing = 0x106c1ff000ull;
    constexpr std::uint64_t FrontEndBytes = 0x180000;
    constexpr std::uint64_t ProducerHash = 0x4b11c0de11223344ull;
    constexpr std::uint64_t ConsumerHash = 0x3506aabbccddeeffull;

    {
        AgcDriver::FrameCaptureWriter writer(source);
        writer.WriteRange(CountImage, CountImageBytes, AgcDriver::FrameRangeKind::Watched, 0x04,
                          AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable |
                              AgcDriver::FrameRangeAccess::Gpu);
        const std::vector<std::byte> snapshot(0x1000, std::byte{0x3d});
        writer.WriteSnapshot(0, CountImage, snapshot);

        auto start = makeCall(FrameCallKind::FrameStart, 1);
        start.values = {0};
        writer.WriteCall(start);

        auto command = makeCall(FrameCallKind::CommandBuffer, 2);
        command.address = FrontEndRing;
        command.size = 0x1000;
        command.queue = 0;
        command.values = {2, 0x1000, 3,
                          AgcDriver::FrameCommandBufferFlags::OutOfBand |
                              AgcDriver::FrameCommandBufferFlags::Targeted |
                              AgcDriver::FrameCommandBufferFlags::RegisterWrites};
        writer.WriteCall(command);

        auto fsrEnable = makeCall(FrameCallKind::RegisterWrite, 3);
        fsrEnable.address = FrontEndRing;
        fsrEnable.size = 0x1000;
        fsrEnable.flags = AgcDriver::FrameRegisterWriteFlags::Fsr;
        fsrEnable.values = {static_cast<std::uint64_t>(FrameRegisterSpace::Context),
                            AgcDriver::FrameRegisterOffsets::PaScFsrEnable, 1, 0x69, 0, 2};
        writer.WriteCall(fsrEnable);

        auto windowLeft = makeCall(FrameCallKind::RegisterWrite, 4);
        windowLeft.address = FrontEndRing;
        windowLeft.size = 0x1000;
        windowLeft.flags = AgcDriver::FrameRegisterWriteFlags::Fsr |
                           AgcDriver::FrameRegisterWriteFlags::FsrWindow;
        windowLeft.values = {static_cast<std::uint64_t>(FrameRegisterSpace::Uconfig),
                             AgcDriver::FrameRegisterOffsets::FsrWindowLeft, 0x960, 0x79, 0, 2};
        writer.WriteCall(windowLeft);

        auto windowRight = makeCall(FrameCallKind::RegisterWrite, 5);
        windowRight.address = FrontEndRing;
        windowRight.size = 0x1000;
        windowRight.flags = AgcDriver::FrameRegisterWriteFlags::Fsr |
                            AgcDriver::FrameRegisterWriteFlags::FsrWindow;
        windowRight.values = {static_cast<std::uint64_t>(FrameRegisterSpace::Uconfig),
                              AgcDriver::FrameRegisterOffsets::FsrWindowRight, 0x540, 0x79, 1, 2};
        writer.WriteCall(windowRight);

        auto producer = makeCall(FrameCallKind::RangeAccess, 6);
        producer.address = CountImage;
        producer.size = CountImageBytes;
        producer.flags = FrameRangeAccessFlags::Watched | FrameRangeAccessFlags::Supplied |
                         FrameRangeAccessFlags::Descriptor | FrameRangeAccessFlags::Image;
        producer.values = {ProducerHash, 0x7461a3dfccdf68ceull,
                           static_cast<std::uint64_t>(AgcDriver::FrameCaptureHook::Operation::ComputeDirect),
                           0, static_cast<std::uint64_t>(AgcDriver::FrameCaptureHook::DescriptorKind::Image),
                           3, CountImage, CountImageBytes,
                           static_cast<std::uint64_t>(FrameRangeDirection::Producer), producer.flags, 5};
        writer.WriteCall(producer);

        auto consumer = makeCall(FrameCallKind::RangeAccess, 7);
        consumer.address = CountImage;
        consumer.size = CountImageBytes;
        consumer.flags = FrameRangeAccessFlags::Watched | FrameRangeAccessFlags::Supplied |
                         FrameRangeAccessFlags::Descriptor | FrameRangeAccessFlags::Image;
        consumer.values = {ConsumerHash, 0x7e9c47116f40ef93ull,
                           static_cast<std::uint64_t>(AgcDriver::FrameCaptureHook::Operation::Draw),
                           1, static_cast<std::uint64_t>(AgcDriver::FrameCaptureHook::DescriptorKind::Image),
                           3, CountImage, CountImageBytes,
                           static_cast<std::uint64_t>(FrameRangeDirection::Consumer), consumer.flags, 6};
        writer.WriteCall(consumer);

        auto end = makeCall(FrameCallKind::End, 8);
        writer.WriteCall(end);
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"calls_format\":4,"
                      "\"capture_ranges\":[{\"address\":41930915840,\"bytes\":1048576},"
                      "{\"address\":45061357568,\"bytes\":1572864}],"
                      "\"start_reason\":\"present\",\"out_of_band\":true,"
                      "\"after_ms\":0,\"duration_ms\":500000}\n");
    }

    const AgcDriver::FrameCaptureReader reader(source);
    check(!reader.Truncated() && reader.Version() == 4, "the synthetic capture is not a complete version 4 capture");
    check(reader.Header().find("\"start_reason\":\"present\"") != std::string::npos,
          "the synthetic capture lost its out-of-band trigger");
    check(reader.Header().find("\"out_of_band\":true") != std::string::npos,
          "the synthetic capture did not mark out-of-band recording");
    check(reader.Header().find("\"capture_ranges\":[") != std::string::npos,
          "the synthetic capture lost its explicit range list");
    check(reader.Calls().size() == 8, "the synthetic capture lost calls");

    const auto buffer = AgcDriver::DecodeCommandBuffer(reader.Calls()[1]);
    check(buffer.flags == (AgcDriver::FrameCommandBufferFlags::OutOfBand |
                           AgcDriver::FrameCommandBufferFlags::Targeted |
                           AgcDriver::FrameCommandBufferFlags::RegisterWrites) &&
              buffer.registerCount == 3,
          "the front-end command-buffer record changed");
    const auto fsr = AgcDriver::DecodeRegisterWrite(reader.Calls()[2]);
    check(fsr.space == FrameRegisterSpace::Context &&
              fsr.offset == AgcDriver::FrameRegisterOffsets::PaScFsrEnable && fsr.value == 1 && fsr.Fsr(),
          "PA_SC_FSR_ENABLE was not recorded");
    const auto window = AgcDriver::DecodeRegisterWrite(reader.Calls()[3]);
    check(window.space == FrameRegisterSpace::Uconfig && window.Fsr() && window.FsrWindow() &&
              window.offset == AgcDriver::FrameRegisterOffsets::FsrWindowLeft && window.value == 0x960,
          "FSR_WINDOW_LEFT was not recorded");
    const auto producer = AgcDriver::DecodeRangeAccess(reader.Calls()[5]);
    check(producer.Producer() && !producer.Consumer() && producer.shaderHash == ProducerHash &&
              producer.address == CountImage && producer.bytes == CountImageBytes &&
              producer.descriptorKind == static_cast<std::uint32_t>(AgcDriver::FrameCaptureHook::DescriptorKind::Image),
          "the producer range-access record changed");
    const auto consumer = AgcDriver::DecodeRangeAccess(reader.Calls()[6]);
    check(consumer.Consumer() && !consumer.Producer() && consumer.shaderHash == ConsumerHash &&
              consumer.shaderOrdinal == 6,
          "the consumer range-access record changed");
}

}

int main() {
    const auto root = std::filesystem::temp_directory_path() /
                      ("aps5-frame-capture-targeted-test-" + std::to_string(getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    testRangeParsing();
    testRangeMatching();
    testTrigger();
    testFsrRegisters();
    testSyntheticProducerConsumerCapture(root);
    std::filesystem::remove_all(root);
    std::puts("agc_frame_capture_targeted_tests: ok");
    return 0;
}
