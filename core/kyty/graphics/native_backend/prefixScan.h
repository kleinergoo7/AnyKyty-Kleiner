#pragma once

// L3-SCAN3: native parallel replacement for guest shader
// 0x817d9d2f8e73938d, now including the FULL guest preamble ported
// host-side (L3-C1). The combined entry RecordPrefixScanCombined records
// [preamble staging copies -> A struct + B-preamble rows] then the scan;
// RecordPrefixScan (scan only) is unchanged for shadow/legacy callers.
//
// Algorithm (Polaris/GFX8, wave64 native, no global scratch):
//   Exactly ONE workgroup of 64 invocations (= one subgroup) is dispatched
//   and loops over ceil(count/64) chunks. Per chunk: load 64 elements (one
//   per lane, zero-padded past count), snapshot them in LDS, barrier,
//   Hillis-Steele inclusive scan in registers via subgroupShuffleUp at
//   offsets 1,2,4,8,16,32 (6 stages), exclusive = inclusive - original,
//   block sum = subgroupShuffle(inclusive, 63), store exclusive+carry,
//   carry += block sum (uniform register). SCAN-OPT: no trailing barrier --
//   every LDS access is the invocation's own snapshot slot (write, read
//   back, next chunk's write), i.e. same-invocation ordered, so there is no
//   cross-invocation LDS reuse to fence; the leading barrier is the
//   aliasing fence (all chunk loads before any store, in==out).
//   Depth is O(ceil(count/64) * (one parallel load + 6 shuffles)) instead
//   of the guest O(count * dependent VMEM round-trip). A multi-workgroup
//   upsweep/scan/downsweep would need ceil(count/64)*4B of global scratch
//   plus cross-workgroup ordering, which the VRAM-constrained target
//   forbids; the single workgroup is the deliberate no-scratch trade.
//   LDS use is 256 bytes (one 64-word chunk snapshot); on a 64KiB/CU LDS
//   budget that never limits occupancy. Occupancy is nevertheless one
//   wave total by construction (registers are a handful of VGPRs: v,
//   orig/inclusive, carry, indices); the win is removing the serial
//   dependent chain, not filling the machine.
//
// Subgroup contract: subgroupSize must be exactly 64 (true on RADV
// POLARIS10/GFX8) and the device must support the subgroup shuffle
// extensions compiled into prefixScan.comp. Anything else: pipeline
// creation / recording fails and the caller falls back to the guest
// shader. No wave32 emulation is attempted (GFX8 has no native wave32).
//
// SCAN-OPT (host-model subgroup plumbing; GPUPrefixSums comparison, MIT
// rev 98d93a4e): the GPU pipeline contract above stays exactly 64 -- the
// embedded SPIR-V hard-codes local_size_x=64 and the shipping target is
// wave64 -- but the offline host models below are parameterized for every
// power-of-two subgroup size in [kPrefixScanMinSubgroupSize,
// kPrefixScanMaxSubgroupSize] = [4, 64], using the reference's laneLog
// formulation (laneLog = countbits(subgroupSize-1) = the Hillis-Steele
// stage count / wave-spine stride; ScanCommon.hlsl:190-191). That makes
// the MODEL portable to wave32/16/8/4 hosts and lets the differential
// tests exercise multi-wave chunk geometry; it does not relax the
// pipeline gate.
//
// Aliasing contract: input and output may be the same buffer at the same
// element offset (the guest in-place case, safe because each chunk is
// fully snapshotted in LDS before any lane stores, and chunks touch
// disjoint elements) or disjoint ranges. Partially overlapping ranges
// at different offsets are rejected. RecordPrefixScan optionally records
// a pre-dispatch pipeline barrier (SHADER/TRANSFER_WRITE ->
// SHADER_READ|SHADER_WRITE on each distinct buffer); the caller owns the
// post-dispatch barrier for its next consumer, exactly as with any
// compute dispatch it records itself.
//
// Count contract (master-plan Amendment 3, verified bounds only): the
// guest count is a raw buffer word at A+108 with no proven range, and a
// garbage word is a proven ring-wedge vector. This module therefore
// NEVER clamps. ValidatePrefixScanCount returns proven=true only when
// (a) the source is host-verified for this dispatch (the +108 word read
// through a clean mirror after its producer completed, a descriptor
// num_records value the integrator has proven equal to the scan length
// -- note num_records is a bound, not the scan length, unless record
// stride is 4 and equality was captured -- or another host-known value)
// AND (b) count <= both input and output capacities derived by the
// integrator from real buffer byte sizes from the given offsets.
// BufferWord108Unverified (raw GPU word, unread by the host) and Unknown
// are unproven: recording returns false and the caller must fall back
// to the guest shader. count > capacity is likewise false, never
// truncated. count==0 with a proven source records nothing and returns
// true (an empty scan is a no-op in the guest loop).
//
// Descriptor contract: the integrator builds descriptor set 0 with
// binding 0 = input buffer and binding 1 = output buffer, both covering
// the buffers from byte offset 0 (VK_WHOLE_SIZE or the full size); the
// subrange selection is done by the push-constant element offsets, the
// single source of truth for offsets in this module. Passing a set
// whose ranges already start at the offsets would double-offset.
//
// Guest preamble inventory (L3-SCAN2, corrected L3-SCAN3 for idxen).
// A = s0/s4 256B struct; B_pre via s8 = A_base + qword(A+32); B_scan via
// s16 = A_base + qword(A+80) (loaded only when s2=(A+24.w0&16)!=0, and
// the scan loop runs only then). All preamble work is lane-uniform.
//   Header: magic pair A+236/A+240 (S_TRAP at 0xa4 if differ; in the
//   recompiled guest the trap block is empty and execution CONTINUES, so
//   a replacement must FALL BACK to guest on mismatch, never suppress),
//   A+144 X2, A+24 X2, A+124, A+108 count, qwords at A+32/A+80.
//   Branch 0xbc: init iff signed(w0(A+24)<<20)>0 iff ((w0&0x800)==0 &&
//   (w0&0xfff)!=0); else merge.
//   IDXEN CORRECTION (L3-SCAN5, supersedes L3-SCAN3's +16): every B_pre
//   BUFFER op is DWORDX4 with idxen and index reg =4. For unformatted
//   MUBUF the vector index is scaled by the transfer size (16B for
//   DWORDX4; the guest scan loop's DWORDX1 index i scaling by 4B is the
//   same rule), so effective byte offset = nominal offset + 64
//   (index*16B) relative to the s8 qword base. L3-SCAN3 assumed 4B units
//   (+16), which the live shadow refuted: with the evidenced geometry
//   qword(A+32)=0 (B_pre nominal == A base), the port's +16 base wrote
//   the init row0 {-1}x4 onto A+16 (guest=0xa9ac/0xc50 preserved input,
//   native=0xffffffff), while the guest's +64 base leaves A+0..63
//   untouched by B_pre stores. The port below works at the EFFECTIVE
//   base (s8+64, kPrefixScanPreambleRowBaseOffsetBytes): init stores
//   (nominal->effective values) at eff+0
//   {-1}x4, eff+112 {-1}x4, eff+16 {+inf,+inf,+inf,-inf}, eff+32
//   {-inf,-inf,+inf,+inf}, eff+48 {+inf,-inf,-inf,-inf}, eff+64/+80/+96
//   = eff+16/+32/+48 images; merge loads eff+0/16/32/48/64/80/96 rows,
//   masks eff+0 {(c!=0?c:0xffffffff)}, MIN3/MAX3 (exact asm register
//   mapping in ComputePrefixScanPreamble; cross-component terms are the
//   guest's, replicated verbatim, incl. minima feeding A+144.c2/.c3 and
//   A+160.c0 and maxima feeding A+160.c1/.c2/.c3).
//   Common tail (0x294-0x30c): A+144 X4 {0,A144+A148,phi21,phi22};
//   A+24 X2 {(A24.w0&0x9fffffff)|0x40000000, A28}; A+128 X3
//   {(A236.w0<<2),(s2!=0),(s2!=0)}; A+160 X4 phis (init {+inf,-inf,-inf,
//   -inf}); A+240 {0}; A+192 {0,37,0,0}; A+224 X4 {0,0,0,0} (overwrites
//   A+236 AFTER A+128 consumed it). No tail store touches A+108.
//
// L3-SCAN3 port (option a, host-side, RETAINED as the offline/host-test
// plan model): the hook downloaded A (256B) and, on merge, the 112B of
// B_pre rows, computed the full plan host-side
// (ComputePrefixScanPreamble: magic/branch/s2/NaN gates, init sentinels,
// merge MIN3/MAX3, tail), uploaded [A-image|Bpre-image] via one staging
// StreamUpload, and RecordPrefixScanCombined copied them to the A and
// B_pre buffers (barriered), then recorded the existing scan on B_scan.
//
// L3-SCAN6 GPU preamble dispatch (supersedes the host plan in the live
// hook): the SCAN5 shadow (runs 6767+6773) proved the host plan still
// mismatched at branch=init region=A off=24 count=1 (guest=0x22022068
// native=0x42022068, bits 29/30): the guest tail store computes
// (A24.w0 & 0x9fffffff)|0x40000000 from the LIVE device A24 word at
// execution time (updated by a same-tick producer), while the host
// plan used the record-time downloaded snapshot (previous tick's
// word). The preamble therefore now runs ON GPU from device-resident
// A/B_pre directly (prefixScanPreamble.comp, single workgroup):
//   - Host (pre-record, from the one A download): magic pair equal,
//     downloaded count <= B_scan capacity (when the downloaded word
//     enables the scan), subgroup==64 for the scan pipeline, the
//     SCAN4 builder-RA gate (replacement only), and A/B_pre/B_scan
//     segment identification via the downloaded qwords. Branch and
//     s2 are NOT host-predicted for the preamble itself: the shader
//     takes the branch from live A+24.
//   - GPU preamble: loads every header scalar + merge rows into
//     registers first, then stores in guest order (init rows /
//     merge mask+MIN3/MAX3 / common tail) in place, so A/B_pre
//     overlap composes naturally. A live magic-pair mismatch, a
//     live qword(A+32/A+80) differing from the host-identified
//     values, or a merge-row NaN sets the status word and stores
//     NOTHING to A/B_pre (no fallback is possible post-record).
//     A live count differing from the host count, exceeding the
//     B_scan capacity, or a live s2 differing from the host
//     prediction sets status bits but the (count-independent)
//     preamble stores still run guest-exactly; the recorded scan
//     (host count/length) is then divergent -- the documented
//     replacement-mode residual, mitigated by the always-available
//     shadow oracle (every 64th dispatch sampled in shadow mode).
//     Counts were measured stable (1 or 8) across thousands of
//     binds, and qwords/branch likewise, so these gates are
//     expected to stay clean; any divergence is visible in the
//     status word and the shadow compare immediately.
//   - Shadow mode under SCAN6: arena copies of A/B_pre/B_scan are
//     made by recorded vkCmdCopyBuffer (executed in-stream, i.e.
//     live device values) and the GPU preamble+scan run on the
//     arena, so the common case is byte-exact; A-region mismatches
//     whose field derives from a live-vs-downloaded gate divergence
//     (qword/count/s2/magic) are the documented artifact class,
//     while B_scan-region mismatches are real defects. The
//     deferred compare additionally reports per-region mismatch
//     dword counts and the preamble status word.
//
// KNOWN SHADOW-COMPARE ARTIFACT -- A-region compare-time overwrites
// (do not chase these as native defects): the deferred shadow
// compare downloads the GUEST span at compare time, long after the
// sampled dispatch executed, while the native arena bytes are the
// frozen result of the arena op. The 256B A struct is a reused
// per-tick working struct: a later producer/dispatch in the same
// tick (or a subsequent tick before the deferred host op runs) may
// overwrite guest A after both the guest and native ops ran, so an
// A-region dword can differ purely because the guest side moved on
// -- this is the documented "A-region compare-time overwrite"
// artifact class, NOT evidence the native preamble/scan diverged.
// A second, related A-only source is live-vs-downloaded gate
// divergence: host-recorded gates (count, predicted s2, q32/q80,
// magic) come from the record-time A download, whereas the GPU
// preamble re-derives branch/s2/count from live device A, so fields
// derived from those (e.g. the A+24 tail word, A+128 scan-enable
// words) can legitimately differ when a same-tick producer updated
// A between download and execution (the preamble status word flags
// exactly those cases). The B_scan region is the clean signal: a
// B_scan-region mismatch is a real defect in the scan (or in the
// count/length actually recorded). Note also that the consumer's
// deferred compare buckets mismatches A-first (A, else B_pre, else
// B_scan), so with the evidenced qword(A+32)=0 geometry the
// effective B_pre rows that lie inside the A struct are counted in
// the A bucket, not the B_pre bucket. When auditing shadow logs,
// therefore: trust B_scan first, treat isolated A-region
// mismatches (especially with a non-zero preamble status word) as
// the known artifact unless they reproduce as B_scan/B_pre-region
// or status-word failures, and use the branch-aware evidence API
// below to state which branch/count a given validation actually
// took instead of re-deriving it from the log line.

#include "graphics/native_backend/backend/vulkanBackend.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>

namespace Libs::Graphics {

class CommandBuffer;
struct GraphicContext;
class BufferCache;
class CommandScheduler;

} // namespace Libs::Graphics

namespace Libs::Graphics::NativeBackend {

inline constexpr uint64_t kPrefixScanGuestShaderHash       = 0x817d9d2f8e73938dull;
// L3-SCAN4 / ENCLOSING_ROUTINES_2 §6.1 (historical, run-6768): dominant
// builder return address for the 817d stub30 dispatch site (99% purity
// over the 6768 builder trace, ENC2 §1). The former claim that
// replacement requires hash AND this RA conjunctively is retired: the
// same RA also fires for >=10 other shaders from the enclosing
// translator, so RA alone is not a safe gate, and the hash alone does
// not prove this dispatch came from the attributed enclosing routine.
// Guest VA kept in-tree per the existing in-tree guest-VA constant
// precedent (e.g. watchdog stub).
// TOKEN-FIX7: STALE across builds (evidence runs 6794-6796: 817d cp_ra ==
// trace guest_pc == 0x2f91f70) and no longer a gate anywhere -- the
// replacement gate is now cp_ra != 0 (builder_ra != 0, origins captured).
// TOKEN-FIX8: token match is parallel telemetry/kind-2 evidence only,
// NOT a replacement conjunct (proof chain is in renderCompute). Kept as
// a historical / telemetry reference value only (no code gate or log
// line uses it after TOKEN-FIX7; verified repo-wide -- sole former use
// was the renderCompute gate); do not reintroduce as a conjunct without
// re-deriving it per build.
inline constexpr uint64_t kPrefixScanDominantBuilderRa     = 0x9330eb6ull;
inline constexpr uint32_t kPrefixScanCountWordOffsetBytes  = 108;
inline constexpr uint32_t kPrefixScanWorkgroupSize         = 64;
inline constexpr uint32_t kPrefixScanLdsBytes              = 64 * sizeof(uint32_t);
inline constexpr uint32_t kPrefixScanPushConstantSize      = 16;
inline constexpr uint32_t kPrefixScanRequiredSubgroupSize  = 64;
// SCAN-OPT: host-model subgroup range (the GPU pipeline still requires
// kPrefixScanRequiredSubgroupSize; see the subgroup contract note above).
inline constexpr uint32_t kPrefixScanMinSubgroupSize        = 4;
inline constexpr uint32_t kPrefixScanMaxSubgroupSize        = 64;
// L3-SCAN3 preamble geometry.
inline constexpr uint32_t kPrefixScanAStructBytes          = 256;
inline constexpr uint32_t kPrefixScanPreambleRowBaseOffsetBytes = 64; // idxen index=4 * 16B (DWORDX4 transfer size); L3-SCAN5
inline constexpr uint32_t kPrefixScanPreambleRowsBytes     = 112;     // 7 rows eff+0..112
inline constexpr uint32_t kPrefixScanPreambleInitBytes     = 128;     // eff+0..128 (incl. nom112 row)
inline constexpr uint32_t kPrefixScanPreambleMergeCopyBytes = 16;     // eff+0 mask row only
// L3-SCAN6 GPU preamble dispatch geometry.
inline constexpr uint32_t kPrefixScanPreamblePushConstantSize = 32;
inline constexpr uint32_t kPrefixScanPreambleStatusBytes      = 4;
// Status word written by the preamble dispatch (binding 2). Hard
// gates (magic/NaN/pointer) are exclusive values with NO A/B_pre
// stores; count/scan-enable divergence bits may combine and the
// preamble stores still run (see header comment).
inline constexpr uint32_t kPrefixScanPreambleStatusOk               = 0u;
inline constexpr uint32_t kPrefixScanPreambleStatusMagicFail        = 1u;
inline constexpr uint32_t kPrefixScanPreambleStatusCountMismatch    = 2u;
inline constexpr uint32_t kPrefixScanPreambleStatusMergeNaN         = 3u;
inline constexpr uint32_t kPrefixScanPreambleStatusPointerMismatch  = 4u;
inline constexpr uint32_t kPrefixScanPreambleStatusScanEnableMismatch = 16u;

[[nodiscard]] constexpr uint32_t PrefixScanChunkCount(uint32_t count) noexcept {
	return count == 0 ? 0 : (count - 1) / kPrefixScanWorkgroupSize + 1;
}

// SCAN-OPT: host-model subgroup plumbing. A subgroup size is usable by the
// models iff it is a power of two in [4, 64] (the range the GPUPrefixSums
// laneLog formulation covers; the GPU pipeline gate is separate and fixed).
[[nodiscard]] constexpr bool PrefixScanIsValidSubgroupSize(uint32_t subgroup_size) noexcept {
	return subgroup_size >= kPrefixScanMinSubgroupSize && subgroup_size <= kPrefixScanMaxSubgroupSize &&
	       (subgroup_size & (subgroup_size - 1)) == 0;
}

// SCAN-OPT: GPUPrefixSums' laneLog = countbits(subgroupSize - 1); for a
// power of two this is log2(subgroupSize), i.e. the Hillis-Steele stage
// count and the wave-granular spine stride. Precondition:
// PrefixScanIsValidSubgroupSize(subgroupSize) (0 would underflow).
[[nodiscard]] constexpr uint32_t PrefixScanLaneLog(uint32_t subgroup_size) noexcept {
	uint32_t lane_log = 0;
	for (uint32_t v = subgroup_size - 1; v != 0; v >>= 1) ++lane_log;
	return lane_log;
}

// SCAN-OPT: chunk count for an arbitrary subgroup size (0 for count==0 or
// subgroup_size==0). PrefixScanChunkCount is the fixed-wave64 form.
[[nodiscard]] constexpr uint32_t PrefixScanChunkCountForSubgroup(uint32_t count,
                                                                 uint32_t subgroup_size) noexcept {
	return count == 0 || subgroup_size == 0 ? 0 : (count - 1) / subgroup_size + 1;
}

enum class PrefixScanCountSource : uint8_t {
	Unknown = 0,
	// Raw word at A+108 with no host verification for this dispatch.
	BufferWord108Unverified,
	// A+108 word verified by the host for this dispatch (clean mirror /
	// readback ordered after its producer). Proven if within capacities.
	BufferWord108HostVerified,
	// Descriptor num_records the integrator proved (by capture) equal to
	// the runtime scan length for this binding. Proven if within caps.
	DescriptorNumRecordsProvenEqual,
	// Any other value the host knows exactly for this dispatch.
	HostKnown,
};

enum class PrefixScanReject : uint8_t {
	None = 0,
	UnprovenCountSource,
	CountExceedsInputCapacity,
	CountExceedsOutputCapacity,
	MisalignedOffset,
	PartialOverlap,
	OffsetOverflow,
	NullBuffer,
	InvalidSubgroupSize,
	InvalidArgument,
	// L3-SCAN3 preamble gates (appended; existing values unchanged).
	MagicPairMismatch,
	MergeInputNaN,
	InvalidPreamblePlan,
	MissingCopyDispatch,
};

struct PrefixScanCountValidation {
	bool            proven = false;
	PrefixScanReject reject = PrefixScanReject::UnprovenCountSource;
	[[nodiscard]] explicit operator bool() const noexcept { return proven; }
};

// Capacities are elements available FROM the respective offset to the end
// of the real host buffer ((buffer_bytes - offset_bytes) / 4), derived by
// the integrator from host buffer sizes -- not from descriptor
// num_records unless record stride is proven to be 4 bytes.
[[nodiscard]] PrefixScanCountValidation ValidatePrefixScanCount(uint32_t count, PrefixScanCountSource source,
                                                                uint32_t input_capacity_elems,
                                                                uint32_t output_capacity_elems) noexcept;

struct PrefixScanDesc {
	VkBuffer             input_buffer         = VK_NULL_HANDLE;
	VkDeviceSize         input_offset_bytes   = 0;
	VkBuffer             output_buffer        = VK_NULL_HANDLE;
	VkDeviceSize         output_offset_bytes  = 0;
	uint32_t             count                = 0;
	uint32_t             input_capacity_elems  = 0;
	uint32_t             output_capacity_elems = 0;
	PrefixScanCountSource count_source        = PrefixScanCountSource::Unknown;
	// Host subgroup size; 0 means "use the pipeline's" (which is gated to
	// 64 at creation). Any other nonzero value must be 64.
	uint32_t             subgroup_size        = 0;
	bool                 barrier_before       = true;
};

struct PrefixScanPushConstants {
	uint32_t count             = 0;
	uint32_t input_offset_elems  = 0;
	uint32_t output_offset_elems = 0;
	uint32_t reserved          = 0;
};
static_assert(sizeof(PrefixScanPushConstants) == kPrefixScanPushConstantSize);

struct PrefixScanPipeline {
	VkDescriptorSetLayout set_layout    = VK_NULL_HANDLE;
	VkPipelineLayout      layout        = VK_NULL_HANDLE;
	VkPipeline            pipeline      = VK_NULL_HANDLE;
	uint32_t              subgroup_size = 0;
	[[nodiscard]] bool valid() const noexcept {
		return set_layout != VK_NULL_HANDLE && layout != VK_NULL_HANDLE && pipeline != VK_NULL_HANDLE &&
		       subgroup_size == kPrefixScanRequiredSubgroupSize;
	}
};

struct PrefixScanPipelineResult {
	bool                 ok       = false;
	PrefixScanPipeline   value{};
	BackendError         error    = BackendError::Ok;
	VkResult             vk_result = VK_SUCCESS;
	std::string          message;
	[[nodiscard]] explicit operator bool() const noexcept { return ok; }
};

// Creates the standalone scan pipeline (own layout: set0 binding0 input
// SSBO readonly, binding1 output SSBO, one 16-byte COMPUTE push range)
// from the embedded prefixScan SPIR-V via the injected dispatch table,
// mirroring VulkanBackend::CreateComputePipeline's cleanup discipline.
// Fails (recording nothing) unless subgroup_size == 64.
[[nodiscard]] PrefixScanPipelineResult CreatePrefixScanPipeline(VkDevice device, const VulkanDispatch& dispatch,
                                                                uint32_t subgroup_size,
                                                                VkPipelineCache pipeline_cache = VK_NULL_HANDLE);
void DestroyPrefixScanPipeline(VkDevice device, const VulkanDispatch& dispatch,
                               PrefixScanPipeline& pipeline) noexcept;

// Minimal record function. Validates EVERYTHING (buffers, alignment,
// subgroup, count provenance/bounds, overlap, dispatch completeness)
// before recording anything; on any failure returns false, stores the
// reason in *reject_out when non-null, records nothing, and the caller
// must fall back to the guest shader (never a clamped scan). On success
// records [pre-barrier] bind pipeline, bind set 0, push {count, in_off,
// out_off, 0}, dispatch(1,1,1) and returns true. count==0 (proven)
// records nothing and returns true.
[[nodiscard]] bool RecordPrefixScan(VkCommandBuffer cmd, const VulkanDispatch& dispatch,
                                    const PrefixScanPipeline& pipeline, VkDescriptorSet set,
                                    const PrefixScanDesc& desc, PrefixScanReject* reject_out = nullptr) noexcept;

[[nodiscard]] const char* PrefixScanRejectName(PrefixScanReject reject) noexcept;

// Full guest-preamble plan computed host-side from downloaded words.
// a_out is the complete post-tail 256B A image; b_pre_out is indexed
// from the EFFECTIVE row base (s8+64): init fills 128B, merge fills the
// 112B of input rows with the first 16B replaced by the mask row.
struct PrefixScanPreamblePlan {
	bool     ok                 = false;
	bool     merge              = false; // false = init branch
	bool     scan_enabled       = false; // s2 = (A+24.w0 & 16) != 0
	uint32_t count              = 0;     // A+108 (guest loop count when s2)
	uint32_t a_out[kPrefixScanAStructBytes / sizeof(uint32_t)]{};
	uint32_t b_pre_out[kPrefixScanPreambleInitBytes / sizeof(uint32_t)]{};
	uint32_t b_pre_copy_bytes   = 0;     // 128 init / 16 merge
};

// Computes the plan from a_words[64] (downloaded A) and, for merge only,
// b_pre_words[28] (downloaded eff-base rows eff+0..112). Returns false
// (plan untouched-ish/ok=false, *reject set) on magic mismatch (caller
// MUST fall back to guest), merge NaN input, or null merge rows.
[[nodiscard]] bool ComputePrefixScanPreamble(const uint32_t* a_words, const uint32_t* b_pre_words,
                                             PrefixScanPreamblePlan* out,
                                             PrefixScanReject* reject_out = nullptr) noexcept;

// ---------------------------------------------------------------------------
// Branch-aware evidence API (additive; zero behavior change to the
// record paths above). The guest dispatch has two orthogonal branch
// dimensions that the consumer previously re-derived ad hoc in log
// lines: (a) the preamble branch, init vs merge, from the live
// A+24 word (init iff (int32_t)(w0<<20) > 0), and (b) whether a scan
// follows the preamble, from s2 = (A+24.w0 & 16) != 0 plus a non-zero
// count. Collapsing those into a single "init vs full-scan" label
// loses exactly the cases the flip audit needs (init+scan and
// merge-only are both real), so the evidence records both axes and
// a combined execution branch. This is a PURE host classification
// of the A snapshot it is handed: under L3-SCAN6 the GPU preamble
// re-derives branch/s2/count from live device A, so when the live
// values diverge from the downloaded snapshot the evidence describes
// the host-side validation that was actually recorded (which is
// what an audit of the flip decision needs), and the preamble
// status word remains the record of any live divergence. No Vulkan
// calls are made by any function in this section.
// ---------------------------------------------------------------------------

enum class PrefixScanPreambleBranch : uint8_t {
	Unknown = 0,
	Init,  // (int32_t)(A+24.w0 << 20) > 0
	Merge, // otherwise (guest merge branch; MIN3/MAX3 + mask row)
};

enum class PrefixScanExecutionBranch : uint8_t {
	Unknown = 0,
	InitOnly,      // init preamble, no scan dispatch follows
	MergeOnly,     // merge preamble, no scan dispatch follows
	InitPlusScan,  // init preamble, scan dispatch follows (s2 && count != 0)
	MergePlusScan, // merge preamble, scan dispatch follows (s2 && count != 0)
};

[[nodiscard]] constexpr PrefixScanPreambleBranch PrefixScanPreambleBranchFromA24Word(uint32_t a24_w0) noexcept {
	return static_cast<int32_t>(a24_w0 << 20u) > 0 ? PrefixScanPreambleBranch::Init
	                                                : PrefixScanPreambleBranch::Merge;
}

[[nodiscard]] constexpr bool PrefixScanScanEnabledFromA24Word(uint32_t a24_w0) noexcept {
	return (a24_w0 & 16u) != 0; // s2
}

[[nodiscard]] constexpr PrefixScanExecutionBranch PrefixScanExecutionBranchFor(
    PrefixScanPreambleBranch preamble_branch, bool scan_will_run) noexcept {
	switch (preamble_branch) {
		case PrefixScanPreambleBranch::Init:
			return scan_will_run ? PrefixScanExecutionBranch::InitPlusScan
			                     : PrefixScanExecutionBranch::InitOnly;
		case PrefixScanPreambleBranch::Merge:
			return scan_will_run ? PrefixScanExecutionBranch::MergePlusScan
			                     : PrefixScanExecutionBranch::MergeOnly;
		case PrefixScanPreambleBranch::Unknown:
		default:
			return PrefixScanExecutionBranch::Unknown;
	}
}

// Per-proof pass/fail for one validation, kept separate so callers
// can apply branch-appropriate gate policy (e.g. the live consumer
// always requires the magic proof, but requires a proven count
// only on the scan-running branches).
struct PrefixScanBranchProofs {
	bool magic_pair_equal             = false; // A+236 == A+240 in the snapshot taken
	bool count_source_proven          = false; // source is a proven PrefixScanCountSource
	bool count_within_input_capacity  = false; // raw count <= input_capacity_elems argument
	bool count_within_output_capacity = false; // raw count <= output_capacity_elems argument
	// True when no scan will run (vacuously sufficient), otherwise
	// count within BOTH capacities handed to the classifier.
	bool scan_capacity_sufficient     = false;
};

struct PrefixScanBranchEvidence {
	PrefixScanPreambleBranch  preamble_branch  = PrefixScanPreambleBranch::Unknown;
	PrefixScanExecutionBranch execution_branch = PrefixScanExecutionBranch::Unknown;
	bool                      scan_enabled     = false; // s2 from the snapshot taken
	bool                      scan_will_run    = false; // scan_enabled && count != 0 (classification only)
	uint32_t                  count            = 0;     // A+108 word from the snapshot taken
	PrefixScanCountSource     count_source     = PrefixScanCountSource::Unknown;
	PrefixScanCountValidation count_validation{};       // ValidatePrefixScanCount(count, ...)
	PrefixScanBranchProofs    proofs{};
	// Canonical span from the EFFECTIVE B_pre row base (s8+64) in
	// the L3-SCAN6 live path: segment identification, the arena
	// copy and the descriptor range all use 128B whenever the
	// branch is known (init writes all 128B; merge reads its rows
	// within the first 112B). 0 when the branch is unknown. The
	// integrator may overwrite with the actual segment/arena span
	// via SetPrefixScanEvidenceSpans before logging.
	uint64_t                  b_pre_span_bytes = 0;
	// Host-plan-equivalent staging copy size (init 128B / merge
	// 16B, matching PrefixScanPreamblePlan::b_pre_copy_bytes). The
	// GPU preamble copies nothing (it operates in place on live
	// device memory); this field is the plan yardstick only.
	uint32_t                  b_pre_copy_bytes = 0;
	// count*4 when scan_will_run, else 0 (64-bit, never truncated).
	uint64_t                  b_scan_span_bytes = 0;
	// True when classified from a full 64-word (256B) A snapshot;
	// false for plan-derived evidence and for failed calls.
	bool                      a_words_valid     = false;
	[[nodiscard]] bool count_proven() const noexcept { return count_validation.proven; }
};

// Classifies branch/count/proofs from a downloaded A snapshot.
// Requires a_word_count >= 64 (the full 256B struct: branch/count
// live at words 6/27 and the magic pair at words 59/60). On success
// returns true and fills *out (even when individual proofs fail --
// returning true means "evidence produced", NOT "gates passed";
// check proofs/count_validation for the gate outcome). On a null or
// short snapshot returns false and resets *out to Unknown/empty.
[[nodiscard]] bool ClassifyPrefixScanBranchEvidence(const uint32_t* a_words, uint32_t a_word_count,
                                                    PrefixScanCountSource count_source,
                                                    uint32_t input_capacity_elems,
                                                    uint32_t output_capacity_elems,
                                                    PrefixScanBranchEvidence* out) noexcept;

// Same classification from an already-computed host plan instead of
// A words (a_words_valid stays false; the magic proof mirrors
// plan->ok, which ComputePrefixScanPreamble only sets after the
// magic gate passed). Returns false (resetting *out) for a null or
// not-ok plan.
[[nodiscard]] bool MakePrefixScanBranchEvidenceFromPlan(const PrefixScanPreamblePlan* plan,
                                                        PrefixScanCountSource count_source,
                                                        uint32_t input_capacity_elems,
                                                        uint32_t output_capacity_elems,
                                                        PrefixScanBranchEvidence* out) noexcept;

// Overwrites the canonical span sizes with the integrator's actual
// spans (e.g. segment remaining bytes or the shadow arena span)
// before logging/auditing. Null evidence is a no-op.
void SetPrefixScanEvidenceSpans(PrefixScanBranchEvidence* evidence, uint64_t b_pre_span_bytes,
                                uint64_t b_scan_span_bytes) noexcept;

[[nodiscard]] const char* PrefixScanPreambleBranchName(PrefixScanPreambleBranch branch) noexcept;
[[nodiscard]] const char* PrefixScanExecutionBranchName(PrefixScanExecutionBranch branch) noexcept;
[[nodiscard]] const char* PrefixScanCountSourceName(PrefixScanCountSource source) noexcept;

// L3-SCAN5 overlap composition. The evidenced runtime geometry is
// qword(A+32)=0, i.e. the EFFECTIVE B_pre rows (nominal+64) lie INSIDE
// the 256B A struct (A+64..A+191 init), overlapping A words that the
// guest common tail also writes. Guest order is B_pre stores first,
// then the A tail, so the final value of an overlapped dword is the
// tail value for tail-written A words and the B_pre row value for all
// other overlapped words. RecordPrefixScanCombined copies the A image
// and then the B_pre image, so neither copy order alone reproduces
// that composition; patch BOTH plan images in the overlap to the
// guest-order final value (then either copy order yields it).
// bpre_eff_rel_a_bytes is (bpre_eff - a_base) in bytes (caller-computed
// from guest addresses). No-op when the ranges do not overlap, the
// offset is not dword-aligned, or the plan is not ok.
void ApplyPrefixScanPreambleOverlap(PrefixScanPreamblePlan* plan, int64_t bpre_eff_rel_a_bytes) noexcept;

// Combined preamble+scan record. scan is the existing PrefixScanDesc for
// B_scan (in==out in-place or disjoint); a_buffer/a_offset is the A
// struct destination (256B copy from staging_a), b_pre_buffer/
// b_pre_offset_bytes is the EFFECTIVE row base (s8 nominal base + 64).
// staging must hold [256B A image][128B Bpre image] prepared host-side
// from plan (caller uploads, e.g. StreamUpload). b_pre_offset_bytes is
// the EFFECTIVE row-base host offset (s8 guest base + 64); the module
// copies plan->b_pre_copy_bytes there directly. Validates everything
// (plan, buffers, alignment, scan count/bounds/overlap) BEFORE recording
// anything; false => caller falls back to guest (never partial-apply).
// Records copies under TRANSFER barriers, then (iff plan->scan_enabled
// && count>0) the scan. cmd_copy_buffer is passed in because the shared
// VulkanDispatch table has no copy entry (not this module's file).
struct PrefixScanCombinedDesc {
	PrefixScanDesc              scan{};
	VkBuffer                    a_buffer              = VK_NULL_HANDLE;
	VkDeviceSize                a_offset_bytes        = 0;
	VkBuffer                    b_pre_buffer          = VK_NULL_HANDLE;
	VkDeviceSize                b_pre_offset_bytes    = 0;
	VkBuffer                    staging_buffer        = VK_NULL_HANDLE;
	VkDeviceSize                staging_a_offset_bytes   = 0;
	VkDeviceSize                staging_b_pre_offset_bytes = 0;
	const PrefixScanPreamblePlan* plan                = nullptr;
	bool                        barrier_before        = true;
};

[[nodiscard]] bool RecordPrefixScanCombined(VkCommandBuffer cmd, const VulkanDispatch& dispatch,
                                            PFN_vkCmdCopyBuffer cmd_copy_buffer,
                                            const PrefixScanPipeline& pipeline, VkDescriptorSet set,
                                            const PrefixScanCombinedDesc& desc,
                                            PrefixScanReject* reject_out = nullptr) noexcept;

// ---------------------------------------------------------------------------
// L3-SCAN6 GPU preamble dispatch. Descriptor contract: the integrator
// builds descriptor set 0 for the preamble pipeline with binding 0 =
// A buffer (range covering the 256B struct from its base offset),
// binding 1 = B_pre buffer (range covering 128B from the EFFECTIVE
// row base s8+64), binding 2 = status buffer (>= 4B). All three are
// the SAME device allocations the guest shader reaches via its
// mirror; the shader indexes from binding element 0, so subrange
// selection is entirely in the descriptor offsets (unlike the scan,
// there are no element-offset push constants besides the gates).
// ---------------------------------------------------------------------------

struct PrefixScanPreamblePushConstants {
	uint32_t host_count               = 0;
	uint32_t scan_capacity_elems      = 0;
	uint32_t host_q32_lo              = 0;
	uint32_t host_q32_hi              = 0;
	uint32_t host_q80_lo              = 0;
	uint32_t host_q80_hi              = 0;
	uint32_t predicted_scan_enabled   = 0;
	uint32_t reserved                 = 0;
};
static_assert(sizeof(PrefixScanPreamblePushConstants) == kPrefixScanPreamblePushConstantSize);

using PrefixScanPreamblePipeline = PrefixScanPipeline;

// Creates the preamble pipeline (own layout: set0 bindings 0/1/2 as
// above, one 32-byte COMPUTE push range) from the embedded
// prefixScanPreamble SPIR-V. No subgroup-size requirement (single
// invocation, lane-uniform work). Destroy with
// DestroyPrefixScanPipeline.
[[nodiscard]] PrefixScanPipelineResult CreatePrefixScanPreamblePipeline(
    VkDevice device, const VulkanDispatch& dispatch,
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE);

struct PrefixScanPreambleDesc {
	VkBuffer     a_buffer             = VK_NULL_HANDLE;
	VkDeviceSize a_offset_bytes       = 0;
	VkDeviceSize a_remaining_bytes    = 0; // from a_offset_bytes; must be >= 256
	VkBuffer     b_pre_buffer         = VK_NULL_HANDLE;
	VkDeviceSize b_pre_offset_bytes   = 0; // EFFECTIVE row base (s8 nominal + 64)
	VkDeviceSize b_pre_remaining_bytes = 0; // from b_pre_offset_bytes; must be >= 128
	VkBuffer     status_buffer        = VK_NULL_HANDLE;
	VkDeviceSize status_offset_bytes  = 0;
	VkDeviceSize status_remaining_bytes = 0; // must be >= 4
	uint32_t     host_count           = 0; // downloaded A+108 (gate only)
	uint32_t     scan_capacity_elems  = 0; // B_scan capacity (gate only)
	uint64_t     host_q32             = 0; // downloaded qword(A+32) (gate only)
	uint64_t     host_q80             = 0; // downloaded qword(A+80) (gate only)
	bool         predicted_scan_enabled = false; // downloaded s2 (gate only)
	bool         barrier_before       = true;
};

// Validates EVERYTHING (buffers, ranges, alignment, dispatch
// completeness) before recording anything; false => caller falls
// back to the guest shader and records nothing. On success records
// [pre-barrier] bind pipeline/set, push constants, dispatch(1,1,1).
[[nodiscard]] bool RecordPrefixScanPreamble(VkCommandBuffer cmd, const VulkanDispatch& dispatch,
                                            const PrefixScanPreamblePipeline& pipeline,
                                            VkDescriptorSet set, const PrefixScanPreambleDesc& desc,
                                            PrefixScanReject* reject_out = nullptr) noexcept;

struct PrefixScanGpuCombinedDesc {
	PrefixScanPreambleDesc preamble{};
	PrefixScanDesc         scan{};
	bool                   run_scan = false;
};

// Combined GPU preamble + scan record: validates BOTH halves before
// recording anything (a scan rejection leaves nothing partially
// applied), then records [barrier -> preamble dispatch -> inter-
// dispatch barrier -> scan dispatch (iff run_scan)]. The scan half
// uses scan.count as its proven host count (callers set the scan
// count_source to BufferWord108HostVerified with the downloaded
// count); scan.barrier_before is superseded by the combined
// barriers. Either descriptor set may be null only when its half
// does not run (scan set null iff !run_scan).
[[nodiscard]] bool RecordPrefixScanGpuCombined(VkCommandBuffer cmd, const VulkanDispatch& dispatch,
                                               const PrefixScanPreamblePipeline& preamble_pipeline,
                                               VkDescriptorSet preamble_set,
                                               const PrefixScanPipeline& scan_pipeline,
                                               VkDescriptorSet scan_set,
                                               const PrefixScanGpuCombinedDesc& desc,
                                               PrefixScanReject* reject_out = nullptr) noexcept;

// GATE-FIX B3: pure host-side validation of a GPU combined desc (no
// Vulkan calls, records nothing). Wraps the same anonymous-namespace
// validators RecordPrefixScanGpuCombined uses in-record (defense in
// depth: the in-record checks stay) plus, in the 4-arg overload,
// pipeline-handle checks. The scan half is validated iff run_scan,
// mirroring the record path exactly (a preamble-only desc may carry
// empty scan buffers/pipeline). False => *reject_out set (None on
// success when non-null); caller must fall back to the guest shader.
[[nodiscard]] bool ValidatePrefixScanGpuCombinedDesc(const PrefixScanGpuCombinedDesc& desc,
                                                     PrefixScanReject*                reject_out = nullptr) noexcept;
[[nodiscard]] bool ValidatePrefixScanGpuCombinedDesc(const PrefixScanGpuCombinedDesc& desc,
                                                     const PrefixScanPreamblePipeline& preamble_pipeline,
                                                     const PrefixScanPipeline&         scan_pipeline,
                                                     PrefixScanReject*                 reject_out = nullptr) noexcept;

[[nodiscard]] const char* PrefixScanPreambleStatusName(uint32_t status) noexcept;

// CPU simulation of the preamble SHADER's semantics over a flat word
// span (the arena/shadow geometry): a_words starts at a_word_offset
// (the 256B A struct), B_pre effective rows start at
// a_word_offset + bpre_eff_rel_a_bytes/4 and may overlap the A struct
// in the same flat array (in-place composition exactly as guest
// stores to aliased device memory). Returns the status word the
// shader would write; on magic/pointer/NaN gates nothing in the
// span is modified. Out-of-span geometry returns
// kPrefixScanPreambleStatusPointerMismatch and modifies nothing.
struct PrefixScanPreambleGpuInputs {
	uint32_t host_count             = 0;
	uint32_t scan_capacity_elems    = 0;
	uint64_t host_q32               = 0;
	uint64_t host_q80               = 0;
	bool     predicted_scan_enabled = false;
	int64_t  bpre_eff_rel_a_bytes   = 0;
};

[[nodiscard]] uint32_t SimulatePrefixScanPreambleGpu(uint32_t* flat_words, uint64_t flat_word_count,
                                                     uint32_t a_word_offset,
                                                     const PrefixScanPreambleGpuInputs& inputs) noexcept;

// PREFIX-FIX1 discriminator for the run-6799 A-region mismatch
// (branch=init, A+24 guest=0x22022168 native=0x42022168, dwordsA=39).
// The native A+24 tail word (w & 0x9fffffff) | 0x40000000 is guest-exact
// (guest asm V_AND_OR_B32 0x9fffffff / 2.0 at 0x2a0, store offset=24 at
// 0x2dc), and the shadow arena starts as an in-stream copy of the live
// guest A, so a one-word native-formula bug would mismatch exactly one
// dword; 39 mismatching dwords instead prove the compare-time guest A
// snapshot is not the post-dispatch state. This pure classifier splits
// every A word into a disjoint partition so the next shadow run states
// WHICH state the guest snapshot actually is: guest==native (landed),
// guest==ident-only (still the record-time downloaded input snapshot),
// or neither (moved to a third state, e.g. overwritten by a later
// producer). It changes no gate or count semantics (log-only).
struct PrefixScanACompareDiscrimination {
	uint32_t word_count     = 0;
	uint32_t eq_native      = 0; // guest == native (incl. all-equal words)
	uint32_t eq_ident_only  = 0; // guest == ident snapshot, guest != native
	uint32_t neither        = 0; // guest differs from both ident and native
	[[nodiscard]] uint32_t mismatched() const noexcept {
		return word_count >= eq_native ? word_count - eq_native : 0;
	}
};

[[nodiscard]] PrefixScanACompareDiscrimination ClassifyPrefixScanACompare(const uint32_t* ident_a_words,
                                                                        const uint32_t* guest_a_words,
                                                                        const uint32_t* native_a_words,
                                                                        uint32_t        word_count) noexcept;

// PREFIX-ACT2 (PREFIX-ACT review MINOR): pure artifact predicate for the
// shadow compare, extracted from the renderer so it is unit-testable.
// Returns true iff the compared A image is a documented pre-state
// ARTIFACT candidate:
//   (a) word_count != 0 and all three spans are non-null (the full 64-word
//       A struct was compared),
//   (b) every guest A word equals the record-time ident snapshot (the
//       guest image is still the pre-state),
//   (c) every mismatch lies in the A region: region_a != 0 and both
//       region_bpre and region_bscan are 0 (the region counts partition
//       the mismatched words), and
//   (d) the A partition shows no third state: neither == 0 and
//       eq_ident_only == mismatched().
// HONEST LIMIT (documented, not solved): (b)+(d) also hold for a native
// bug that FAILED TO WRITE where the guest PRESERVES input -- such a bug
// is indistinguishable from the pre-state artifact by this predicate.
// It therefore classifies the artifact shape honestly; it does NOT prove
// native correctness. Callers must additionally require the compare to
// be Wait-proven and the artifact-tolerant mode to be enabled.
[[nodiscard]] bool ClassifyPrefixScanArtifact(const uint32_t* ident_a_words,
                                              const uint32_t* guest_a_words,
                                              const uint32_t* native_a_words,
                                              uint32_t        word_count,
                                              uint32_t        region_a,
                                              uint32_t        region_bpre,
                                              uint32_t        region_bscan) noexcept;

// PREFIX-FIX6: overlay a separately snapshotted B_pre post image onto the
// guest flat compare image in guest store order (B_pre init/mask stores,
// then the common A tail, then the B_scan loop). Distinct guest bindings
// for the A struct and B_pre are distinct host buffers (twins) when their
// VA ranges overlap, so a single merged snapshot copy sequence cannot
// represent the guest VA post-state: the B_pre copy overwrites the A
// copy's A-tail words inside the overlap with the B twin's stale mirror,
// and an A-first sequence symmetrically loses B_pre-only rows. The
// caller snapshots B_pre into scratch past the flat span and calls this
// after the flat memcpy. Words written by the A tail (A-relative word
// set in the definition, derived from the common-tail stores) keep the
// A-copy value because the tail stores last in guest order; words in
// the B_scan range keep the earlier copy when run_scan (scan stores
// last). Pure host-side; bounds-checked, no-op on any inconsistent
// argument (nulls, misaligned rels/sizes, out-of-span targets never
// partially applied for the offending word).
void OverlayPrefixScanBPreOnGuestImage(uint32_t*       guest_flat_words,
                                       uint64_t        span_bytes,
                                       uint64_t        a_rel_bytes,
                                       uint64_t        bpre_rel_bytes,
                                       const uint32_t* bpre_words,
                                       uint64_t        bpre_bytes,
                                       uint64_t        bscan_rel_bytes,
                                       uint64_t        bscan_bytes,
                                       bool            run_scan) noexcept;

// L3-SCAN4 dispatch-site integration (shared by the DispatchDirect record
// lambda and the thin-replay sites in renderThin.cpp; implemented in
// renderCompute.cpp, which owns the renderer-side state). Env gates mirror
// the record path: KYTY_PREFIXSCAN_SHADOW=1 samples every 64th 817d
// dispatch into a scratch arena with a deferred full-span compare (no RA
// required); KYTY_PREFIXSCAN_REPLACE=1 replaces non-sampled dispatches
// only when hash (caller-checked) AND builder_ra != 0 (TOKEN-FIX7: was ==
// kPrefixScanDominantBuilderRa, stale across builds -- see the constant)
// AND every existing proof gate passes.
// A segment is one bound buffer: guest address/size plus its current host
// buffer/offset (null buffer = unusable for segment resolution).
struct PrefixScanSiteSegment {
	uint64_t     address     = 0;
	uint64_t     size        = 0;
	VkBuffer     buffer      = VK_NULL_HANDLE;
	VkDeviceSize host_offset = 0;
	bool         written     = false;
};

// PREFIX-FIX2: compare-owned post-dispatch snapshot descriptor. Filled by
// TryPrefixScanAtDispatchSite ONLY on the ShadowRecorded arm (valid=true);
// the CALLER records the copies via RecordPrefixScanShadowSnapshot
// immediately AFTER its guest 817d dispatch is recorded in the same command
// segment (DispatchDirect: after vk_buffer.dispatch; thin sites: after
// CommitThinDispatch). Copies mirror the arena pre-copies exactly (A 256B,
// B_pre 128B, B_scan count*4 when run_scan) but target a separate
// compare-owned snapshot buffer that guest code never writes, so the
// deferred compare reads the true post-dispatch guest state instead of
// re-downloading guest ranges that a later op in the same submit may
// already have rebuilt (run-6799 PREFIX-MISMATCH verdict).
struct PrefixScanSnapshotCopy {
	VkBuffer     src_buffer  = VK_NULL_HANDLE;
	VkDeviceSize src_offset  = 0;
	VkDeviceSize dst_offset  = 0;
	VkDeviceSize size        = 0;
};

struct PrefixScanShadowSnapshot {
	bool                   valid            = false; // PREFIX-FIX2
	CommandBuffer*         command_buffer   = nullptr; // PREFIX-FIX2
	VkBuffer               snapshot_buffer  = VK_NULL_HANDLE; // PREFIX-FIX2
	PrefixScanSnapshotCopy copies[3]        = {}; // PREFIX-FIX2: A, B_pre, B_scan
	uint32_t               copy_count       = 0; // PREFIX-FIX2
};

struct PrefixScanSiteInput {
	CommandBuffer*    command_buffer = nullptr;
	GraphicContext*   graphics       = nullptr;
	BufferCache*      buffer_cache   = nullptr;
	CommandScheduler* scheduler      = nullptr;
	// PREFIX-FIX2: optional caller-owned out-slot for the post-dispatch
	// snapshot descriptor (see PrefixScanShadowSnapshot). Null = legacy
	// guest-download compare (defensive fallback; all in-tree callers set it).
	PrefixScanShadowSnapshot* shadow_snapshot = nullptr;
	uint32_t          subgroup_size  = 0;
	uint32_t          groups[3]      = {0, 0, 0};
	// Builder guest RA for THIS dispatch (ComputeDispatchTrace current
	// scope); 0 = unknown/unavailable (replacement must not fire).
	uint64_t builder_ra = 0;
	// op-ts suspect window (record-path: AnySyncBudgetSkipThisFrame);
	// blocks both shadow and replacement, matching the record gate.
	bool suspect = false;
	std::span<const PrefixScanSiteSegment> segments;
};

enum class PrefixScanSiteOutcome : uint8_t {
	Guest = 0,          // run the guest dispatch (thin replay or record path)
	ShadowRecorded,     // native op recorded to arena; guest still runs
	Replaced,           // native op recorded to real buffers; guest suppressed
};

inline bool PrefixScanShadowEnabled() {
	static const bool enabled = [] {
		const char* setting = std::getenv("KYTY_PREFIXSCAN_SHADOW");
		return setting != nullptr && std::string_view(setting) == "1";
	}();
	return enabled;
}

// AM2-SAMPLE: sampled-shadow stride in dispatches. Default 64 (unchanged
// behavior); a validation run may set 1 to sample every dispatch so the
// validated evidence bar is reachable within one run. Per-tick recording
// suppression still bounds recorded shadows to one per scheduler tick.
inline uint64_t PrefixScanSampleStride() {
	static const uint64_t stride = [] {
		const char* setting = std::getenv("KYTY_PREFIXSCAN_SAMPLE_STRIDE");
		if (setting == nullptr || *setting == '\0') return uint64_t {64};
		char*             end    = nullptr;
		const unsigned long long parsed = std::strtoull(setting, &end, 10);
		if (end == setting || *end != '\0' || parsed == 0) return uint64_t {64};
		return static_cast<uint64_t>(parsed);
	}();
	return stride;
}

inline bool PrefixScanReplaceEnabled() {
	static const bool enabled = [] {
		const char* setting = std::getenv("KYTY_PREFIXSCAN_REPLACE");
		return setting != nullptr && std::string_view(setting) == "1";
	}();
	return enabled;
}

inline bool PrefixScanIntegrationEnabled() {
	return PrefixScanShadowEnabled() || PrefixScanReplaceEnabled();
}

[[nodiscard]] PrefixScanSiteOutcome TryPrefixScanAtDispatchSite(const PrefixScanSiteInput& input);

// PREFIX-FIX2: record the in-stream post-dispatch snapshot copies described
// by a filled PrefixScanShadowSnapshot. MUST be called by the caller AFTER
// the guest dispatch has been recorded (same CommandRecorder stream), so
// execution order is guest dispatch -> snapshot copies. No-op when
// !snapshot.valid. Implemented in renderCompute.cpp next to the site.
// PREFIX-FIX4: the helper records an explicit eComputeShader ->
// eTransfer barrier (srcAccess eShaderRead|eShaderWrite,
// dstAccess eTransferRead|eTransferWrite) before the copies, so this
// dispatch's shader writes are visible to the copies' transfer reads;
// the former ShaderAccessBarrier leading barrier (dstAccess
// eMemoryRead|eMemoryWrite) never named eTransferRead and empirically
// let the copies read the pre-dispatch state (run-6802). Trailing
// barrier and per-tick suppression/counter protocol are unchanged.
void RecordPrefixScanShadowSnapshot(const PrefixScanShadowSnapshot& snapshot);

// Host-side models (no Vulkan), used by the offline correctness proof
// and available to the integrator for differential checks. The serial
// reference is the guest semantics; the chunked model mirrors the GLSL
// (LDS snapshot per 64-chunk, Hillis-Steele shuffleUp stages, lane-63
// block sum, running carry), including exact in-place aliasing.
void PrefixScanHostReference(const uint32_t* input, uint32_t* output, uint32_t count) noexcept;
void PrefixScanHostChunkedModel(const uint32_t* input, uint32_t* output, uint32_t count) noexcept;

// SCAN-OPT: the same chunked model for an arbitrary power-of-two subgroup
// size in [4, 64] (PrefixScanLaneLog Hillis-Steele stages, lane
// subgroup_size-1 block sum, running carry). No-op for a null span or an
// invalid subgroup size. The 3-argument form above is exactly this with
// subgroup_size == kPrefixScanWorkgroupSize (64).
void PrefixScanHostChunkedModel(const uint32_t* input, uint32_t* output, uint32_t count,
                                uint32_t subgroup_size) noexcept;

// SCAN-OPT: vectorized wave-scan host model (GPUPrefixSums
// ScanCommon.hlsl:69-101 shape, host-only -- no GPU shader uses it yet).
// Each lane owns elements_per_lane CONSECUTIVE elements of a chunk
// (chunk = subgroup_size * elements_per_lane): it serially scans them, the
// wave-level scan prefixes the per-lane totals (the host loop is the exact
// WavePrefixSum semantics: exclusive sum of lower lanes), and the running
// chunk carry is added. The whole chunk is snapshotted before any store, so
// exact in-place aliasing behaves like the scalar model. No-op for null
// spans, an invalid subgroup size, or elements_per_lane == 0.
void PrefixScanHostVectorizedChunkedModel(const uint32_t* input, uint32_t* output, uint32_t count,
                                          uint32_t subgroup_size, uint32_t elements_per_lane) noexcept;

// Pure host-side expected-output helper for offline differential
// tests (no Vulkan calls): computes the expected post-scan B_scan
// words, i.e. the exclusive prefix sum (mod 2^32) of the INITIAL
// B_scan words, into bscan_expected_out[0..count).
//
// Note the input is the initial B_scan content, NOT the A struct:
// expected B_scan words cannot be derived from A alone -- A supplies
// only the branch/s2/count classification (see
// ClassifyPrefixScanBranchEvidence, which reads the count from
// A+108); the scan's own input words must come from B_scan itself
// (downloaded/arena snapshot taken before the scan runs).
//
// Bounds-checked, unlike the void helpers above (which silently
// no-op on null): returns false and writes nothing when either span
// holds fewer than count words (or has a null data pointer with
// count > 0). count == 0 always succeeds and writes nothing.
// Entries at/after count in bscan_expected_out are untouched.
// Exact in-place aliasing (input.data() == output.data()) is
// supported, matching the guest in-place case; other partial
// overlaps are not supported. Wrapping uint32_t addition is the
// guest semantics, so no overflow is reported.
[[nodiscard]] bool ComputeExpectedPrefixScanBScanWords(std::span<const uint32_t> bscan_input_words,
                                                       uint32_t count,
                                                       std::span<uint32_t> bscan_expected_out) noexcept;

} // namespace Libs::Graphics::NativeBackend
