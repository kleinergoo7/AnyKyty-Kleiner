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
// Weak declaration: in DLL mode KytyShim/src/*.cpp (incl. EntryGpu.cpp) is
// replaced by host/DllHost.cpp, which does not define this symbol, and the
// libSceAgc unit tests may link without the shim; a null weak address then
// means "no host consumer" and the mint is skipped.
#if defined(__GNUC__) || defined(__clang__)
extern "C" __attribute__((weak)) void AgcDriverL3BuilderShadowRecord_nid_no_patch(
    const std::uint32_t* packet, std::uint64_t callerReturn, std::uint64_t dataAddr, std::uint32_t threadGroupX,
    std::uint32_t threadGroupY, std::uint32_t threadGroupZ);
#else
extern "C" void AgcDriverL3BuilderShadowRecord_nid_no_patch(const std::uint32_t* packet, std::uint64_t callerReturn,
                                                            std::uint64_t dataAddr, std::uint32_t threadGroupX,
                                                            std::uint32_t threadGroupY, std::uint32_t threadGroupZ);
#endif

namespace {

// Private const: guest return address of the 817d stub30 site (keep in sync
// with prefixScan.h kPrefixScanDominantBuilderRa and EntryGpu.cpp
// L3ShadowBuilderRa). RA alone is not sufficient (this site also serves
// other shaders), so the token additionally requires 1x1x1 geometry here
// and a matching derived data_addr host-side, and the CP consumer re-proves
// shader_hash == 817d before logging a match.
constexpr std::uint64_t kL3ShadowBuilderRa = 0x9330eb6ull;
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
// check, this derivation only gates minting.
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
    if (L3ShadowEnabled() && threadGroupX == 1u && threadGroupY == 1u && threadGroupZ == 1u) {
        const auto caller_return =
            reinterpret_cast<std::uintptr_t>(__builtin_extract_return_addr(__builtin_return_address(0)));
        // Mint for every 1x1x1 dispatch when shadow is enabled; the CP-side
        // token match (token_ra == cp_ra) is the discriminator. Gating the
        // mint on the trace-derived RA (0x9330eb6) produced zero tokens:
        // in this TU the builder frame's return address is the CP-side
        // caller (0x2f91f70 class), not the trace PC.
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
