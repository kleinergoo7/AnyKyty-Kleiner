#include "prx/libSceAgc/Cb/include/Dispatch.hpp"

#include "prx/libSceAgc/Command/include/Packet.hpp"
#include "prx/libSceAgc/Command/include/DispatchTrace.hpp"
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <string_view>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

// L3 shadow token mint (ENC-IMPL Phase 1, ENCLOSING_ROUTINES_2.md section
// 10): implemented host-side in KytyShim EntryGpu.cpp, same nid_no_patch
// pattern as AgcDriverRecordComputePacketOrigin above/below. Shadow only:
// the PM4 packet is always emitted first; this call never suppresses it.
// L3 Phase-2 prep (ENCLOSING_ROUTINES_2.md section 11): this builder
// deliberately does NOT read KYTY_L3_BUILDER_SUPPRESS. Packet emission
// (Emit + TraceDispatch + mint below) is byte-for-byte Phase-1 behavior in
// every env combination; any future Tier-A excision happens host-side at
// the EntryGpu submit drain (deferred to main, log-only plumbing today),
// and a Tier-B builder-level drop would be a separate, later workstream.
// Changing that requires re-proving RA+data_addr at this seam -- RA alone
// is insufficient.
// TOKEN-DERIVE (ENCLOSING_ROUTINES_2.md section 12): mint is record-all --
// this builder forwards every dispatch (shadow on; TOKEN-GROUP record-all) and EntryGpu
// records RA + derived data_addr as-is; no expected-address gate exists at
// mint/stamp/drain any more (expected addr is telemetry baseline only,
// KYTY_L3_BUILDER_SHADOW_DATA_ADDR). The CP-side match in renderCompute.cpp
// (token_data == cs_regs.data_addr, token_ra == cp_ra, hash == 817d) is the
// sole authority. This file's behavior is unchanged by TOKEN-DERIVE.
// Strong declaration (required): the guest loader resolves
// AgcDriver*_nid_no_patch by NID across PRX boundaries (same as
// AgcDriverRecordComputePacketOrigin); a weak undefined symbol stays null
// at runtime and the mint never fires. In DLL mode KytyShim/src/*.cpp
// (incl. EntryGpu.cpp) is replaced by host/DllHost.cpp, which provides a
// no-op stub for this symbol, so the chain is inert there (tokens never
// mint; CP consume null-skips weak). The `!= nullptr` check at the call
// site below is a formality the compiler folds away for a strong symbol.
extern "C" void AgcDriverL3BuilderShadowRecord_nid_no_patch(const std::uint32_t* packet, std::uint64_t callerReturn,
                                                            std::uint64_t dataAddr, std::uint32_t threadGroupX,
                                                            std::uint32_t threadGroupY, std::uint32_t threadGroupZ);

namespace {

// The CP consumer re-proves token_data/token_ra and shader_hash == 817d
// before logging a match.
constexpr std::uint32_t kComputePgmLo = 0x20cu;  // COMPUTE_PGM_LO (pm4.h mirror)
constexpr std::uint32_t kComputePgmHi = 0x20du;  // COMPUTE_PGM_HI (pm4.h mirror)
constexpr std::uint64_t kMaxShadowScanDw = 1ull << 20;

bool L3ShadowEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("KYTY_L3_BUILDER_SHADOW");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return enabled;
}

// Best-effort data_addr (shader guest address) for the packet just emitted:
// forward PM4 parse of buffer->bottom..packet tracking the last
// SET_SH_REG COMPUTE_PGM_LO/HI writes, mirroring the EntryGpu builder-trace
// walk and pm4Handlers.cpp decode exactly (LO: addr bits 8..39, HI: byte at
// bits 40..47). Returns 0 (unresolved, host-side drops+counts the token) on
// a malformed/oversized/non-type-3 prefix, an indirect-register write, a
// clear-state/context-state reset, or when no LO/HI write precedes the
// packet. The builder has no module-registry lookup API (host renderer
// state is not reachable from this guest-side TU); the CP consumer's
// resolved program (shader_hash + cs_regs.data_addr) is the authoritative
// check. TOKEN-DERIVE: this derivation no longer gates minting on the
// derived VALUE -- EntryGpu records it as-is and drops only the unresolved
// (0 = no COMPUTE_PGM pair derived) case, counted there.
std::uint64_t DeriveComputeDataAddr(const CommandBuffer* buffer, const std::uint32_t* packet) {
    if (buffer == nullptr || buffer->bottom == nullptr || packet == nullptr || packet < buffer->bottom) return 0;
    const std::uint64_t count = static_cast<std::uint64_t>(packet - buffer->bottom);
    if (count == 0 || count > kMaxShadowScanDw) return 0;
    std::uint64_t data_addr = 0;
    std::uint64_t position = 0;
    while (position < count) {
        const std::uint32_t header = buffer->bottom[position];
        if (header == 0x80000000u || (header & 0x3fffff00u) == 0x3fff1000u) {
            ++position;
            continue;
        }
        if ((header >> 30u) != 3u) return 0;
        const std::uint64_t length = static_cast<std::uint64_t>(((header >> 16u) & 0x3fffu) + 2u);
        if (length < 2u || length > count - position) return 0;
        const std::uint32_t opcode = (header >> 8u) & 0xffu;
        const std::uint32_t* body = buffer->bottom + position + 1;
        const std::uint64_t body_count = length - 1;
        if (opcode == 0x76u && body_count >= 2u) {  // SET_SH_REG
            for (std::uint64_t i = 1; i < body_count; ++i) {
                const std::uint32_t reg = body[0] + static_cast<std::uint32_t>(i - 1);
                if (reg == kComputePgmLo) {
                    data_addr &= 0xFFFFFF00000000FFull;
                    data_addr |= static_cast<std::uint64_t>(body[i]) << 8u;
                } else if (reg == kComputePgmHi) {
                    data_addr &= 0xFFFF00FFFFFFFFFFull;
                    data_addr |= (static_cast<std::uint64_t>(body[i]) & 0xffu) << 40u;
                }
            }
        } else if (opcode == 0x63u || opcode == 0x12u) {  // SET_SH_REG_IND / CLEAR_STATE
            data_addr = 0;
        } else if (opcode == 0x10u && ((header >> 2u) & 0x3fu) == 0x1au) {  // NOP R_CONTEXT_STATE
            data_addr = 0;
        }
        position += length;
    }
    return data_addr;
}

}  // namespace

extern "C" {

std::uint32_t* APS5_VABI sceAgcCbDispatch(CommandBuffer* buf, std::uint32_t threadGroupX, std::uint32_t threadGroupY, std::uint32_t threadGroupZ, std::uint32_t modifier) {
    auto* packet = Agc::Command::Emit(buf, 0x15u, {threadGroupX, threadGroupY, threadGroupZ, (modifier & 0xa038u) | 0x41u}, __func__);
    Agc::Command::TraceDispatch(packet, 5, __builtin_extract_return_addr(__builtin_return_address(0)));
    // L3 shadow token (Phase 1): record only, never suppress. RA is computed
    // in this frame (__builtin_return_address of a helper would be wrong).
    // TOKEN-GROUP: mint for EVERY CbDispatch when shadow is enabled -- the
    // former threadGroupX/Y/Z==1x1x1 conjunct is removed. Evidence run 6794:
    // minted=1, unresolved=10, stamped=0; the guest emits real thread counts
    // (e.g. 559x1x1) so the builder-side 1x1x1 gate almost never passed, while
    // CP-side converted groups are 1x1x1 only after the thread-dimensions
    // rewrite (a different domain from builder threadGroup*). Groups are
    // recorded as-is: EntryGpu L3ShadowRecordToken stores token.groups[0..2]
    // verbatim from these params, and the CP match (token_ra == cp_ra,
    // token_data == cs data_addr, hash == 817d) remains the sole authority.
    // TOKEN-GROUP ring pressure: record-all now offers every CbDispatch
    // (25k+/run observed in builder-trace) to EntryGpu's 4096-slot ring.
    // EntryGpu drops at mint on try_lock failure or a full ring (dropped
    // counter), so blocking/memory stay bounded, but drain is head-bound:
    // the first 4096 tokens fill the ring, the head (oldest) is likely
    // non-817d/unstamped/mismatched, and CP pops only on a full match.
    // Stale-head drop (K=16) clears a head only after 16 consecutive stale
    // classifications, which occur only at 817d-hash dispatches, and most
    // later tokens may still be dropped at mint capacity while unconsumed
    // tokens occupy the ring (log-only; drops counted at mint).
    // SCANPOP-MINORS: CP-side scan-pop now leapfrogs stamped matches
    // (TOKEN-SCANPOP); head-bound behavior remains only for
    // unstamped/non-matching heads (K=16 stale-drop) and mint-capacity
    // pressure from interior tombstones.
    if (L3ShadowEnabled()) {  // TOKEN-GROUP: single cached-bool check first; no behavior change when shadow off
        const auto caller_return =
            reinterpret_cast<std::uintptr_t>(__builtin_extract_return_addr(__builtin_return_address(0)));
        // TOKEN-GROUP: mint for every dispatch when shadow is enabled; the
        // CP-side token match (token_ra == cp_ra) is the discriminator.
        // Gating the mint on the trace-derived RA (0x9330eb6) produced zero
        // tokens: in this TU the builder frame's return address is the
        // CP-side caller (0x2f91f70 class), not the trace PC.
        if (true) {
            if (const auto record_token = &AgcDriverL3BuilderShadowRecord_nid_no_patch; record_token != nullptr) {
                record_token(packet, static_cast<std::uint64_t>(caller_return), DeriveComputeDataAddr(buf, packet),
                             threadGroupX, threadGroupY, threadGroupZ);
            }
        }
    }
    return packet;
}

uint32_t APS5_VABI sceAgcCbDispatchGetSize(void) {
    return 20;
}

}
