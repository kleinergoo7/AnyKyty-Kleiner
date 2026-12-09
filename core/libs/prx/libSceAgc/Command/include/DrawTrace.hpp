#pragma once

#include <cstdint>
#include <cstdlib>
#include <string_view>

// Draw-origin tracing (H-C3), the draw analogue of DispatchTrace.hpp.
//
// Declared here only: the host-side definition of
// AgcDriverRecordDrawOrigin_nid_no_patch is added by the integrator
// (EntryGpu.cpp forwarder + DllHost no-op stub, mirroring
// AgcDriverRecordComputePacketOrigin_nid_no_patch). Until that definition
// lands, any binary that links the instrumented DcbDraw builders has an
// undefined reference to this symbol; the builders' objects compile fine.
//
// Expected host ring semantics (integrator implements; cf.
// ComputeDispatchTrace in guest_gpu/command_processor/computeDispatchOrigin.h):
//   Record(packet, count, callerReturn):
//     - gated on the same env var (exactly "1"); null packet or count
//       outside [3, 16] (the as-built draw packet sizes) is ignored;
//     - keyed by packet address in a direct-mapped ring (same slot hash as
//       the compute ring), storing {packet address, count, callerReturn,
//       words[0..count)}; a slot collision overwrites (last writer wins) —
//       a lost origin is dropped, never misattributed;
//     - called from guest builder threads, so it must be mutex-guarded.
//   Capture(span, submit) at command-processor draw resolution:
//     - returns the stored callerReturn only on an exact match of packet
//       address, count, and every word; any mismatch (guest patching via
//       *PatchSet* mutators or the returned packet pointer, packet reuse,
//       inline-built packets) yields origin 0, never a guessed caller.
//     - `span` must be the packet exactly as built: for the single-packet
//       draws (Index/IndexAuto/IndexOffset/IndexIndirect/DrawIndirect) that
//       is the draw packet itself; for the composite IndirectMulti (16 dw)
//       and IndexMultiInstanced (15 dw) packets it is the whole allocation
//       (0x79 preamble + draw packet + 0x79 trailer), so the CP draw handler
//       must present the span starting 3 dwords before the draw header it
//       decoded — presenting only the inner draw subpacket will (correctly,
//       by exact match) never resolve. Resolving composites is optional
//       first-slice scope; never relax the exact-match rule to make them fit.
//
// callerReturn is the guest return address captured at the builder boundary
// (see the call sites in DcbDraw/src/DrawIndexed.cpp and DrawNonIndexed.cpp),
// not a host-shim address: taken here it names the guest caller of the
// builder, which is the whole point (DUMP_CAPTURE_DESIGN.md §3.1).
extern "C" void AgcDriverRecordDrawOrigin_nid_no_patch(const std::uint32_t* packet, std::uint32_t count,
                                                       std::uint64_t callerReturn);

namespace Agc::Command {

inline void TraceDraw(const std::uint32_t* packet, std::uint32_t count, const void* callerReturn) {
    static const bool enabled = [] {
        const auto* value = std::getenv("KYTY_DRAW_ORIGINS");
        return value != nullptr && std::string_view(value) == "1";
    }();
    if (enabled) {
        AgcDriverRecordDrawOrigin_nid_no_patch(packet, count, reinterpret_cast<std::uintptr_t>(callerReturn));
    }
}

}
