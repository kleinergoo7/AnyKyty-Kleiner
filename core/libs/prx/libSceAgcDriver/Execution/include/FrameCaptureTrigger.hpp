#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMECAPTURETRIGGER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_FRAMECAPTURETRIGGER_HPP

#include <cstdint>

namespace AgcDriver {

// The event that made the recorder consider starting. Flip is the historical
// boundary trigger; Submit/Present/Timer are the Phase 8 out-of-band triggers.
enum class FrameCaptureStartEvent : std::uint32_t {
    Submit = 0,
    Flip = 1,
    Present = 2,
    Timer = 3,
};

enum class FrameCaptureStartReason : std::uint32_t {
    None = 0,
    Submit = 1,
    Flip = 2,
    Present = 3,
    Timer = 4,
    TriggerFile = 5,
};

struct FrameCaptureTriggerConfig {
    // APS5_FRAME_CAPTURE_AT_FLIP: 0 starts at the first submit; N >= 1 starts
    // after N flip boundaries.
    std::uint64_t atFlip = 1;
    // APS5_FRAME_CAPTURE_AFTER_MS: start at the first event at/after this host
    // time. Zero disables the time trigger.
    std::uint64_t afterMs = 0;
    // APS5_FRAME_CAPTURE_AT_PRESENT: start at an out-of-band VideoOut present
    // even when no flip ever happens.
    bool atPresent = false;
    // APS5_FRAME_CAPTURE_TRIGGER is set. The trigger file takes precedence over
    // the flip/time/present modes once it appears.
    bool triggerFile = false;
    // APS5_FRAME_CAPTURE_FRAMES: boundary count for the capture.
    std::uint64_t frames = 10;
};

struct FrameCaptureTriggerState {
    FrameCaptureStartEvent event = FrameCaptureStartEvent::Timer;
    std::uint64_t elapsedMs = 0;
    // Completed flip boundaries before this event.
    std::uint64_t boundaries = 0;
    // The trigger file exists. `triggerFrames` is the positive count read from
    // it, or zero when the file has no count and the existing frames value is
    // retained.
    bool triggerFileSeen = false;
    std::uint64_t triggerFrames = 0;
};

// Pure start decision shared by FrameRecorder and the capture tests. Returning
// anything other than None means the recorder should start at this event.
// `config.frames` is updated from `state.triggerFrames` when the trigger file
// provides a positive count.
inline FrameCaptureStartReason EvaluateFrameCaptureTrigger(FrameCaptureTriggerConfig& config,
                                                           const FrameCaptureTriggerState& state) {
    if (config.triggerFile) {
        if (!state.triggerFileSeen) return FrameCaptureStartReason::None;
        if (state.triggerFrames != 0) config.frames = state.triggerFrames;
        return FrameCaptureStartReason::TriggerFile;
    }
    if (config.afterMs != 0) {
        // The host-time threshold is a gate: do not start at an earlier flip,
        // submit or present even when another trigger mode is enabled.
        return state.elapsedMs >= config.afterMs ? FrameCaptureStartReason::Timer : FrameCaptureStartReason::None;
    }
    if (config.atFlip == 0 && state.event == FrameCaptureStartEvent::Submit) return FrameCaptureStartReason::Submit;
    if (config.atPresent && state.event == FrameCaptureStartEvent::Present) return FrameCaptureStartReason::Present;
    if (config.atFlip != 0 && state.event == FrameCaptureStartEvent::Flip && state.boundaries >= config.atFlip) {
        return FrameCaptureStartReason::Flip;
    }
    return FrameCaptureStartReason::None;
}

inline const char* FrameCaptureStartReasonName(FrameCaptureStartReason reason) {
    switch (reason) {
    case FrameCaptureStartReason::None: return "none";
    case FrameCaptureStartReason::Submit: return "submit";
    case FrameCaptureStartReason::Flip: return "flip";
    case FrameCaptureStartReason::Present: return "present";
    case FrameCaptureStartReason::Timer: return "timer";
    case FrameCaptureStartReason::TriggerFile: return "trigger-file";
    }
    return "none";
}

}

#endif
