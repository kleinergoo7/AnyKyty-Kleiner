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
//   carry += block sum (uniform register), barrier before LDS reuse.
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
// L3-SCAN3 port (option a, host-side): the hook downloads A (256B) and,
// on merge, the 112B of B_pre rows, computes the full plan host-side
// (ComputePrefixScanPreamble: magic/branch/s2/NaN gates, init sentinels,
// merge MIN3/MAX3, tail), uploads [A-image|Bpre-image] via one staging
// StreamUpload, and RecordPrefixScanCombined copies them to the A and
// B_pre buffers (barriered), then records the existing scan on B_scan.
// No new shader/SPIR-V and no tiny preamble dispatch are needed because
// the count/branch validation already forces the A (and merge-row)
// downloads; the copies are <=384B. Merge float NaN inputs are
// UNPROVEN (V_MIN3/MAX3 NaN propagation is not replicated) -> fallback.
// Shadow mode records the combined op into a scratch arena replicating
// the guest A/B_pre/B_scan span and byte-compares the WHOLE span.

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
// L3-SCAN4 / ENCLOSING_ROUTINES_2 §6.1: dominant builder return address for
// the 817d stub30 dispatch site (99% purity over the 6768 builder trace,
// ENC2 §1). Replacement requires hash AND this RA conjunctively: the same
// RA also fires for >=10 other shaders from the enclosing translator, so RA
// alone is not a safe gate, and the hash alone does not prove this dispatch
// came from the attributed enclosing routine. Guest VA kept in-tree per the
// existing in-tree guest-VA constant precedent (e.g. watchdog stub).
inline constexpr uint64_t kPrefixScanDominantBuilderRa     = 0x9330eb6ull;
inline constexpr uint32_t kPrefixScanCountWordOffsetBytes  = 108;
inline constexpr uint32_t kPrefixScanWorkgroupSize         = 64;
inline constexpr uint32_t kPrefixScanLdsBytes              = 64 * sizeof(uint32_t);
inline constexpr uint32_t kPrefixScanPushConstantSize      = 16;
inline constexpr uint32_t kPrefixScanRequiredSubgroupSize  = 64;
// L3-SCAN3 preamble geometry.
inline constexpr uint32_t kPrefixScanAStructBytes          = 256;
inline constexpr uint32_t kPrefixScanPreambleRowBaseOffsetBytes = 64; // idxen index=4 * 16B (DWORDX4 transfer size); L3-SCAN5
inline constexpr uint32_t kPrefixScanPreambleRowsBytes     = 112;     // 7 rows eff+0..112
inline constexpr uint32_t kPrefixScanPreambleInitBytes     = 128;     // eff+0..128 (incl. nom112 row)
inline constexpr uint32_t kPrefixScanPreambleMergeCopyBytes = 16;     // eff+0 mask row only

[[nodiscard]] constexpr uint32_t PrefixScanChunkCount(uint32_t count) noexcept {
	return count == 0 ? 0 : (count - 1) / kPrefixScanWorkgroupSize + 1;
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

// L3-SCAN4 dispatch-site integration (shared by the DispatchDirect record
// lambda and the thin-replay sites in renderThin.cpp; implemented in
// renderCompute.cpp, which owns the renderer-side state). Env gates mirror
// the record path: KYTY_PREFIXSCAN_SHADOW=1 samples every 64th 817d
// dispatch into a scratch arena with a deferred full-span compare (no RA
// required); KYTY_PREFIXSCAN_REPLACE=1 replaces non-sampled dispatches
// only when hash (caller-checked) AND builder_ra ==
// kPrefixScanDominantBuilderRa AND every existing proof gate passes.
// A segment is one bound buffer: guest address/size plus its current host
// buffer/offset (null buffer = unusable for segment resolution).
struct PrefixScanSiteSegment {
	uint64_t     address     = 0;
	uint64_t     size        = 0;
	VkBuffer     buffer      = VK_NULL_HANDLE;
	VkDeviceSize host_offset = 0;
	bool         written     = false;
};

struct PrefixScanSiteInput {
	CommandBuffer*    command_buffer = nullptr;
	GraphicContext*   graphics       = nullptr;
	BufferCache*      buffer_cache   = nullptr;
	CommandScheduler* scheduler      = nullptr;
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

// Host-side models (no Vulkan), used by the offline correctness proof
// and available to the integrator for differential checks. The serial
// reference is the guest semantics; the chunked model mirrors the GLSL
// (LDS snapshot per 64-chunk, Hillis-Steele shuffleUp stages, lane-63
// block sum, running carry), including exact in-place aliasing.
void PrefixScanHostReference(const uint32_t* input, uint32_t* output, uint32_t count) noexcept;
void PrefixScanHostChunkedModel(const uint32_t* input, uint32_t* output, uint32_t count) noexcept;

} // namespace Libs::Graphics::NativeBackend
