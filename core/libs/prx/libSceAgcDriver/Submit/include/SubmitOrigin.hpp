#pragma once

// Guest-PC submit-origin recording for the T0 AGC tap (RAGE-native backend
// Phase 1, stream L1 integrator wiring). Mirrors Agc::Command::TraceDispatch:
// guest-side submit exports capture their own return address (a guest VA,
// since libSceAgcDriver runs as guest code) and record the submit span; the
// tap at SubmitDescriptor captures it only on exact addr+count+head-words
// match. Gated on KYTY_AGC_TAP being set (non-empty), same env as the tap.

#include <cstdint>
#include <cstdlib>
#include <string_view>

extern "C" void AgcDriverRecordSubmitOrigin_nid_no_patch(const std::uint32_t* packet, std::uint32_t count,
                                                         std::uint64_t callerReturn);

namespace AgcDriver::SubmitOrigin {

inline bool Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("KYTY_AGC_TAP");
        return value != nullptr && std::string_view(value) != "";
    }();
    return enabled;
}

inline void Trace(const std::uint32_t* packet, std::uint32_t count, std::uint64_t caller_return) {
    if (Enabled() && packet != nullptr && count != 0) {
        AgcDriverRecordSubmitOrigin_nid_no_patch(packet, count, caller_return);
    }
}

inline std::uint64_t GuestReturnAddress(const void* return_address) {
    return reinterpret_cast<std::uint64_t>(return_address);
}

} // namespace AgcDriver::SubmitOrigin

#define AGC_SUBMIT_GUEST_RA() \
    AgcDriver::SubmitOrigin::GuestReturnAddress( \
        __builtin_extract_return_addr(__builtin_return_address(0)))
