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
// records RA as-is; data_addr=0 (walk-derived at stamp time) (TOKEN-FIX6); no expected-address gate exists at
// mint/stamp/drain any more (expected addr is telemetry baseline only,
// KYTY_L3_BUILDER_SHADOW_DATA_ADDR). The CP-side match in renderCompute.cpp
// (effective token data == cs_regs.data_addr, token_ra == cp_ra, hash == 817d)
// is the sole authority; effective data is the token's stamped_data_addr
// when present, else its mint-time data_addr (TOKEN-FIX5 MINOR-2; the
// builder passes 0 since TOKEN-FIX4, so the stamped walk value governs).
// This file's behavior is unchanged by TOKEN-DERIVE.
// TOKEN-FIX4: data_addr derivation moved from this builder to the EntryGpu
// stamp walk (BuilderTraceWalk tracks COMPUTE_PGM_LO/HI across the whole
// submit). The builder-side forward scan of the current buffer prefix
// returned 0 for almost every dispatch (PGM state set in earlier/indirect
// buffers; run 6795: minted=53, unresolved=11846), starving the token ring.
// This builder now always passes data_addr=0; EntryGpu admits zero-data
// tokens and the effective data at match time is the stamped walk value.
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

// TOKEN-FIX4: the builder-side DeriveComputeDataAddr forward scan (and its
// kComputePgmLo/Hi + scan-cap constants) is deleted: derivation now lives in
// the EntryGpu stamp walk, which sees the full submit stream. Builder cost
// of the mint is zero beyond the record call itself.

bool L3ShadowEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("KYTY_L3_BUILDER_SHADOW");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return enabled;
}

// TOKEN-FIX4: DeriveComputeDataAddr deleted (see namespace note above). The
// CP consumer's resolved program (shader_hash + cs_regs.data_addr) remains
// the authoritative check; the stamp walk supplies the effective data_addr.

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
    // effective token data == cs data_addr, hash == 817d) remains the sole
    // authority (TOKEN-FIX5 MINOR-2: effective = stamped_data_addr if
    // present else mint data_addr; builder passes 0 since TOKEN-FIX4).
    // TOKEN-FIX10: mint filtering lives at the EntryGpu record entry
    // (L3ShadowRecordToken, KYTY_L3_TOKEN_MINT_FILTER default on: raw groups
    // 1x1x1 only, counted as mint_filtered there), NOT at this call site --
    // this builder keeps offering every dispatch (packet emission and this
    // call are unchanged), and EntryGpu already receives threadGroupX/Y/Z
    // verbatim so the filter + counter need no new API. Record-all legacy is
    // restored with KYTY_L3_TOKEN_MINT_FILTER=0.
    // TOKEN-GROUP ring pressure: record-all now offers every CbDispatch
    // (25k+/run observed in builder-trace) to EntryGpu's ring (16384 slots
    // since TOKEN-FIX10).
    // EntryGpu drops at mint on try_lock failure or a full ring (dropped
    // counter), so blocking/memory stay bounded, but drain is head-bound:
    // the first 16384 tokens fill the ring, the head (oldest) is likely
    // non-817d/unstamped/mismatched, and CP pops only on a full match.
    // Stale-head drop (K=16) clears a head only after 16 consecutive stale
    // classifications, which occur only at 817d-hash dispatches, and most
    // later tokens may still be dropped at mint capacity while unconsumed
    // tokens occupy the ring (log-only; drops counted at mint).
    // TOKEN-FIX4 ring pressure: admission is now limited by capacity only
    // (zero-data tokens are admitted; derive moved to the stamp walk), so
    // ~12k previously-unresolved offers/run now contend for the same
    // 16384 slots -- drops at mint (try_lock/full) are counted in `dropped`.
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
                // TOKEN-FIX4: data_addr=0 always at mint (derivation moved to
                // the EntryGpu stamp walk); RA + groups recorded as-is. The
                // shadow-off single-bool gate above remains first.
                record_token(packet, static_cast<std::uint64_t>(caller_return), 0,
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
