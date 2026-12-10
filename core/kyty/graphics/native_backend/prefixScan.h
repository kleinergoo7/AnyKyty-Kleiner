#pragma once

// L3-SCAN: native parallel replacement for the serial exclusive prefix-sum
// loop of guest shader 0x817d9d2f8e73938d (`out[i]=acc_before_i; acc+=in[i]`,
// acc wraps mod 2^32, 1x1x1 dispatch, one active lane in the guest form).
// This module replaces ONLY that scan loop. It does not port the guest
// preamble (header validation, row init/merge, A-struct stores at
// A+144/24/128/160/240/192/224): a DispatchDirect hook must not suppress
// the guest dispatch until that preamble is ported by its integrator.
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
// Guest preamble inventory (L3-SCAN2, from the 817d guest disassembly in
// probe-outputs/817d9d2f8e73938d.log, RDNA2 decode + IR; A = s0/s4-based
// 256B struct view, B = s8/s16-based array view, same guest base in
// probe logs with *(A+80)==0, i.e. B_base = A_base + *(A+80)). Exactly
// which stores a scan-loop-only replacement would MISS if it suppressed
// the guest dispatch (all lane-uniform, executed by lane 0 of the wave):
//   Header: loads A+236 X2 (magic pair, S_TRAP 1 at 0xa4 if the two
//   dwords differ), A+144 X2, A+24 X2, A+124 (flag), A+108 (count, also
//   reloaded in the loop), A+80 (B pointer, only when (A+24 & 16)!=0).
//   Branch at 0xbc on signed(A+24.word0 << 20) > 0 selects init vs merge.
//   Init path (0xc0-0x198), 8x BUFFER_STORE_DWORDX4 to B via s8
//   (idxen, v14=4): B+0 {-1,-1,-1,-1}, B+112 {-1,-1,-1,-1},
//   B+16 {+inf,+inf,+inf,-inf}, B+32 {-inf,-inf,+inf,+inf},
//   B+48 {+inf,-inf,-inf,-inf}, B+64 = B+16 image, B+80 = B+32 image,
//   B+96 = B+48 image (sentinel rows, 0x7f800000/0xff800000 bit patterns).
//   Merge path (0x19c-0x28c): loads 7 rows B+0/16/32/48/64/80/96 X4,
//   1x BUFFER_STORE_DWORDX4 to B+0: per component c, (row0.c != 0 ?
//   row0.c : 0xffffffff) (SelectU32 in IR $7). MIN3/MAX3 merges of the 7
//   rows feed only registers (no stores) for the common tail below.
//   Common tail (0x294-0x30c, both paths), 7 stores to A via s4:
//   A+144 X4 {0, A144+A148, phi21, phi22}; A+24 X2
//   {(A+28 & 0x9fffffff) | 0x40000000, A+32 unchanged}; A+128 X3
//   {A236.word0 << 2, (s2!=0), (s2!=0)} with s2 = (A+24.word0 & 16);
//   A+160 X4 {phi_min0, phi_max1, phi_max2, phi_max3} (init: {+inf,-inf,
//   -inf,-inf}; merge: componentwise MIN3/MAX3 results); A+240 X1 {0};
//   A+192 X4 {0, 37, 0, 0}; A+224 X4 {0,0,0,0}. Then the scan loop runs
//   only if s2 != 0; count = *(A+108) reloaded at 0x310.
//   Totals: init path 8+7 stores / 32+22 dwords written; merge path 1+7
//   stores / 4+22=26 dwords (the "26 buffer stores" of POLARIS_KERNELS).
//   None of the common stores touches A+108, so the count word is stable
//   across the preamble. The B stores DO touch the scan input: init
//   rewrites B[0..32), merge rewrites B[0..4), i.e. with the measured
//   counts (1 or 8) the preamble rewrites part or all of B[0..count)
//   before the guest loop reads it.
//
// Replacement-mode port design (NOT implemented in L3-SCAN2; shadow mode
// keeps the guest dispatch, so no store is missed there): to suppress
// the guest dispatch later, option (a) preferred -- record the preamble
// as host-side native stores in the same dispatch slot, before the scan:
//   * header validation + branch selection on host-downloaded A words
//     (A+236 pair equality -> skip+log on mismatch, mirroring S_TRAP's
//     no-op effect here; A+24 bit11 sign test; s2 bit4 gate);
//   * init arm: 8 X4 stores of the constant sentinel images above
//     (StreamUpload of constant rows + buffer copy, or a fill dispatch);
//   * merge arm needs the 7 row loads + MIN3/MAX3: do it in a tiny
//     preamble compute dispatch (or extend prefixScan.comp with a
//     preamble mode) reading B rows and writing B+0 mask row + the
//     phi values consumed by A+144/A+160;
//   * common tail: 7 stores to A computed host-side from downloaded A
//     words (A+144 sum, A+28 mask-or, A+236<<2, s2 booleans, constants)
//     except the two phi fields which come from the merge dispatch.
//   Option (b), proving the preamble stores no-ops at the hook site, is
//   refuted by the inventory above for init (rewrites B[0..32)) and is
//   only conditionally true for merge when every row0 component is
//   already nonzero (mask store then writes back identical values) --
//   that condition is data-dependent and must be checked per dispatch
//   on downloaded B[0..4), so (b) collapses into (a)'s validation step.
//   Until (a) lands, replacement mode must stay off; shadow mismatches
//   at i>=1 for count>1 are the expected preamble signature, and the
//   shadow harness logs them with the first-divergence index.

#include "graphics/native_backend/backend/vulkanBackend.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace Libs::Graphics::NativeBackend {

inline constexpr uint64_t kPrefixScanGuestShaderHash       = 0x817d9d2f8e73938dull;
inline constexpr uint32_t kPrefixScanCountWordOffsetBytes  = 108;
inline constexpr uint32_t kPrefixScanWorkgroupSize         = 64;
inline constexpr uint32_t kPrefixScanLdsBytes              = 64 * sizeof(uint32_t);
inline constexpr uint32_t kPrefixScanPushConstantSize      = 16;
inline constexpr uint32_t kPrefixScanRequiredSubgroupSize  = 64;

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

// Host-side models (no Vulkan), used by the offline correctness proof
// and available to the integrator for differential checks. The serial
// reference is the guest semantics; the chunked model mirrors the GLSL
// (LDS snapshot per 64-chunk, Hillis-Steele shuffleUp stages, lane-63
// block sum, running carry), including exact in-place aliasing.
void PrefixScanHostReference(const uint32_t* input, uint32_t* output, uint32_t count) noexcept;
void PrefixScanHostChunkedModel(const uint32_t* input, uint32_t* output, uint32_t count) noexcept;

} // namespace Libs::Graphics::NativeBackend
