#pragma once

#include <cstdint>
#include <cstdlib>
#include <string_view>

// Submit-span origin hook (experimental RAGE-native backend, Workstream L1).
//
// Mirrors DispatchTrace.hpp / TraceDispatch exactly, but records the origin
// of a whole submit span (packet buffer base + dword count) into the T0 ring
// (AgcDriverRecordSubmitOrigin_nid_no_patch, KytyShim/src/EntryGpu.cpp).
// The ring later matches on exact address + count + first-8-words, so this
// must be called with the *final* submit descriptor, immediately before the
// submit is handed to AgcDriver::Submit -- never at Emit/Allocate time for
// sub-packets inside a command buffer (see BUILDER_ORIGINS.md).
//
// Gate: KYTY_AGC_TAP presence (non-empty path), identical to the T0 tap's
// own gate in EntryGpu.cpp (Tap::Init). When unset this is a single cached
// getenv check and a predictable branch.
//
// STATUS: header only by design. The only call sites where the final
// addr+dw_num exists (sceAgcDriverSubmit{Dcb,Acb,CommandBuffer} and the
// SubmitMulti* exports) live in libSceAgcDriver/Submit/src/*.cpp, which is
// outside this workstream's ownership (libSceAgc/** only). The libSceAgc
// builders (Cb/DcbFlow/Acb/DcbDraw Emit sites) cannot produce a matching
// record: the final span base/count are unknown while a buffer is being
// built, and guest PatchSet mutators may rewrite head words afterwards
// (mismatch => origin dropped by the ring, never guessed). Wiring is
// specified, site by site, in docs/dev/experimental/BUILDER_ORIGINS.md.

extern "C" void AgcDriverRecordSubmitOrigin_nid_no_patch(const std::uint32_t* packet, std::uint32_t count,
                                                           std::uint64_t callerReturn);

namespace Agc::Command {

inline void TraceSubmit(const std::uint32_t* packet, std::uint32_t count, const void* callerReturn) {
    static const bool enabled = [] {
        const auto* value = std::getenv("KYTY_AGC_TAP");
        return value != nullptr && value[0] != '\0';
    }();
    if (enabled) {
        AgcDriverRecordSubmitOrigin_nid_no_patch(packet, count, reinterpret_cast<std::uintptr_t>(callerReturn));
    }
}

}
