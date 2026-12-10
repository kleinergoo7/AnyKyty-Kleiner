#pragma once

// L3-C2: native ballot-compaction replacement for the loop-C output
// transformation of guest shader 0xfb3ca6c727da6121. Semantics recovery,
// the narrowed proven contract, and every fallback condition are in
// docs/dev/experimental/l3/VISIBILITY.md; this header states only what
// the code enforces.
//
// What is replaced (and only this): given N candidate 24-byte AABB
// records {min0,min1,min2,max0,max1,max2} (6 float words, the Loop-B
// record layout) and a per-candidate live word, produce
//   * the live records compacted in candidate order into an output
//     record array (capacity >= N),
//   * a header count word = number of live records,
//   * a header merged AABB = component-wise min of the three min
//     components and max of the three max components over the live
//     records, or {+inf,+inf,+inf,-inf,-inf,-inf} when none are live.
// One workgroup of 64 loops over 64-candidate chunks: subgroupBallot
// popcount for the chunk live count, a Hillis-Steele shuffle-up
// exclusive prefix for each live lane's destination slot, a predicated
// scatter, and a shuffle-xor butterfly min/max reduction folded into a
// register accumulator. No global atomics, no ticket word, no scratch
// buffer beyond the caller's own buffers.
//
// What is NOT replaced: the sentinel walk (Loop A), the indexed gather
// and class screening (Loop B), the packed ticket/counter mutation, or
// the choice of which candidates are live. The integrator must supply
// a live mask proven equal to the guest live predicate for this
// dispatch and a candidate array proven equal to the guest Loop-B
// staged records; the guest shader's own buffers in its own layout are
// never read by this module. See VISIBILITY.md for the buffer mapping
// (guest merged AABB at header+152, ticket buffer, s48 staging) and
// why full-shader equivalence is not claimed.
//
// Fallback rule (never clamp): RecordVisibilityCompact returns false
// and records nothing unless every proof below holds, and the caller
// must then run the guest shader. Proofs required:
//   * subgroup size exactly 64 (Polaris/GFX8; no wave32 emulation),
//   * candidate count N from a proven source (host-verified readback
//     ordered after its producer, a descriptor num_records the
//     integrator proved equal to N at stride 24, or another
//     host-known value) with N within candidate/mask/output capacities,
//   * live-mask source proven equal to the guest live predicate,
//   * no NaN component in any LIVE record, proven by a host screen of
//     the staged candidates the integrator actually binds (guest
//     Loop-B class screening is one possible proof path for records it
//     staged, not an assumption this module makes -- DS_MIN/MAX_F32
//     NaN payload behaviour is order-dependent, so NaN inputs are
//     unproven here, exactly as in ComputePrefixScanPreamble),
//   * record-aligned offsets, in-range header count/merged words, and
//     disjoint accessed ranges (no candidate/output/mask/header
//     overlap in any single VkBuffer).
// Inf, denormal, signed-zero and finite extremes in live records are
// handled exactly: min/max is evaluated on the IEEE-order key of the
// bit pattern (sign-flip transform), under which -0/+0, denormals and
// infinities order exactly as GCN V_MIN/V_MAX_F32 do on non-NaN
// operands, and the operation is associative, so the butterfly order
// and the guest sequential fold produce identical bits. The host
// models below implement the same key order and reject live NaNs.
//
// Descriptor contract (same discipline as prefixScan.h): the
// integrator builds descriptor set 0 with bindings 0..3 covering each
// buffer from byte offset 0 (VK_WHOLE_SIZE or full size); subrange
// selection is by the push-constant word offsets, the single source of
// truth here. Passing a set whose ranges already start at the offsets
// would double-offset.

#include "graphics/native_backend/backend/vulkanBackend.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace Libs::Graphics::NativeBackend {

inline constexpr uint64_t kVisibilityGuestShaderHash      = 0xfb3ca6c727da6121ull;
inline constexpr uint32_t kVisibilityGuestNodeRowStride   = 120;
inline constexpr uint32_t kVisibilityRecordWords          = 6;
inline constexpr uint32_t kVisibilityRecordBytes          = 24;
inline constexpr uint32_t kVisibilityWorkgroupSize        = 64;
inline constexpr uint32_t kVisibilityPushConstantSize     = 32;
inline constexpr uint32_t kVisibilityRequiredSubgroupSize = 64;
inline constexpr uint32_t kVisibilityPosInfBits           = 0x7f800000u;
inline constexpr uint32_t kVisibilityNegInfBits           = 0xff800000u;
// Hook slot-layout hypothesis (renderCompute.cpp DispatchIndirectThreads,
// unproven until shadow evidence derives it): 48-byte staging slots, the
// sentinel word at slot word 0, the 24-byte record at slot +16 bytes.
inline constexpr uint32_t kVisibilitySlotBytes                 = 48;
inline constexpr uint32_t kVisibilitySlotWords                 = kVisibilitySlotBytes / sizeof(uint32_t);
inline constexpr uint32_t kVisibilitySlotSentinelWordOffset    = 0;
inline constexpr uint32_t kVisibilitySlotRecordWordOffset      = 4; // +16 bytes
inline constexpr uint32_t kVisibilitySlotSentinel30            = 30;
inline constexpr uint32_t kVisibilitySlotSentinelMinusOne      = 0xffffffffu;

[[nodiscard]] constexpr uint32_t VisibilityChunkCount(uint32_t count) noexcept {
	return count == 0 ? 0 : (count - 1) / kVisibilityWorkgroupSize + 1;
}

enum class VisibilityCountSource : uint8_t {
	Unknown = 0,
	// Candidate count read from a guest buffer word with no host
	// verification for this dispatch.
	BufferWordUnverified,
	// Candidate count verified by the host for this dispatch (clean
	// mirror / readback ordered after its producer).
	BufferWordHostVerified,
	// Descriptor num_records the integrator proved (by capture) equal
	// to the runtime candidate count for this binding at stride 24.
	DescriptorNumRecordsProvenEqual,
	// Any other value the host knows exactly for this dispatch.
	HostKnown,
};

enum class VisibilityLiveSource : uint8_t {
	Unknown = 0,
	// Mask contents have some derivation, but equality with the guest
	// live predicate for this dispatch was not proven.
	DerivedUnproven,
	// Integrator proved the mask words equal the guest live predicate
	// (node not sentinel 30/-1 and passes the guest Loop-B/C gates)
	// for every candidate of this dispatch.
	GuestLivePredicateProvenEqual,
	// Host-known mask from a non-guest producer the integrator owns.
	HostKnown,
};

enum class VisibilityReject : uint8_t {
	None = 0,
	UnprovenCountSource,
	UnprovenLiveSource,
	LiveNaNUnscreened,
	CountExceedsCandidateCapacity,
	CountExceedsMaskCapacity,
	CountExceedsOutputCapacity,
	HeaderCountOutOfRange,
	HeaderMergedOutOfRange,
	MisalignedOffset,
	RecordMisalignedOffset,
	PartialOverlap,
	OffsetOverflow,
	NullBuffer,
	InvalidSubgroupSize,
	InvalidArgument,
};

struct VisibilityCountValidation {
	bool               proven = false;
	VisibilityReject   reject = VisibilityReject::UnprovenCountSource;
	[[nodiscard]] explicit operator bool() const noexcept { return proven; }
};

// Capacities are records/words available FROM the respective offset to
// the end of the real host buffer, derived by the integrator from real
// buffer byte sizes -- not from descriptor num_records unless record
// stride 24 equality was captured.
[[nodiscard]] VisibilityCountValidation ValidateVisibilityCount(uint32_t count, VisibilityCountSource source,
                                                                uint32_t candidate_capacity_records,
                                                                uint32_t mask_capacity_words,
                                                                uint32_t output_capacity_records) noexcept;

struct VisibilityDesc {
	// Role 0: candidate 24-byte AABB records (guest Loop-B staging).
	VkBuffer     candidate_buffer           = VK_NULL_HANDLE;
	VkDeviceSize candidate_offset_bytes     = 0; // record-aligned (24)
	uint32_t     candidate_capacity_records = 0; // records from offset to buffer end
	// Role 1: one live word per candidate (nonzero = live).
	VkBuffer     live_mask_buffer           = VK_NULL_HANDLE;
	VkDeviceSize live_mask_offset_bytes     = 0;
	uint32_t     live_mask_capacity_words   = 0; // words from offset to buffer end
	// Role 2: compacted output records.
	VkBuffer     output_buffer              = VK_NULL_HANDLE;
	VkDeviceSize output_offset_bytes        = 0; // record-aligned (24)
	uint32_t     output_capacity_records    = 0; // records from offset to buffer end
	// Role 3: header. The count word and the 6 merged words are written
	// at the two offsets below (guest mapping: merged at header+152).
	VkBuffer     header_buffer              = VK_NULL_HANDLE;
	VkDeviceSize count_offset_bytes         = 0;
	VkDeviceSize merged_offset_bytes        = 0;
	uint32_t     header_capacity_words      = 0; // words from buffer base to buffer end

	uint32_t             count            = 0; // candidate count N
	VisibilityCountSource count_source   = VisibilityCountSource::Unknown;
	VisibilityLiveSource  live_source    = VisibilityLiveSource::Unknown;
	// True only when the integrator host-screened the exact staged
	// candidates it binds and proved no LIVE record has a NaN
	// component (dead records may hold anything; they are neither
	// stored nor reduced). False => unproven => guest path.
	bool                  live_nan_screened_proven = false;
	// Host subgroup size; 0 means "use the pipeline's" (gated to 64 at
	// creation). Any other nonzero value must be 64.
	uint32_t              subgroup_size   = 0;
	bool                  barrier_before  = true;
};

struct VisibilityPushConstants {
	uint32_t count               = 0;
	uint32_t candidate_offset_words = 0;
	uint32_t mask_offset_words   = 0;
	uint32_t output_offset_words = 0;
	uint32_t count_offset_words  = 0;
	uint32_t merged_offset_words = 0;
	uint32_t reserved0           = 0;
	uint32_t reserved1           = 0;
};
static_assert(sizeof(VisibilityPushConstants) == kVisibilityPushConstantSize);

// Pure capacity/alignment/overlap/provenance proof. Returns None iff
// recording is proven in-range and semantically gated. Never clamps.
[[nodiscard]] VisibilityReject ValidateVisibilityDesc(const VisibilityDesc& desc) noexcept;

// Diagnostics evidence for ValidateVisibilityDesc: the aggregate reject
// (identical, gate for gate and in the same order, to the value
// ValidateVisibilityDesc returns for the same desc) plus per-proof
// detail so the consumer can log WHY without re-deriving anything.
// Scalar echoes and the simple provenance/capacity comparisons are
// populated even when an earlier gate fails; sequential gate flags
// (offsets_word_aligned, buffers_present, offset_no_overflow,
// header_*_in_range, ranges_disjoint) are set only when that gate was
// reached and passed, so false there means "failed or not reached".
//
// live_mask_popcount / any_live_nan are SUPPLEMENTARY host-screen
// results over the optional caller-supplied arrays (not over desc,
// which carries no host pointers): they never change reject, and in
// particular a clean host NaN screen here does NOT promote the desc
// live_nan_screened_proven gate -- the integrator must still set that
// flag itself after screening the arrays it binds, exactly as before.
// When live_words is non-null it must cover desc.count words; when
// candidates is non-null (and a NaN screen is wanted) it must cover
// 6*desc.count words; lengths cannot be checked from raw pointers.
// live_mask_popcount_valid is true iff live_words was supplied (or
// count==0, vacuously); live_nan_screen_valid is true iff both arrays
// were supplied (or count==0, vacuously).
struct VisibilityDescEvidence {
	VisibilityReject      reject                      = VisibilityReject::InvalidArgument;
	bool                  proven                      = false;
	[[nodiscard]] explicit operator bool() const noexcept { return proven; }

	uint32_t              count                       = 0;
	VisibilityCountSource count_source                = VisibilityCountSource::Unknown;
	uint32_t              candidate_capacity_records  = 0;
	uint32_t              live_mask_capacity_words    = 0;
	uint32_t              output_capacity_records     = 0;
	uint32_t              header_capacity_words       = 0;
	VisibilityLiveSource  live_source                 = VisibilityLiveSource::Unknown;
	uint32_t              subgroup_size_declared      = 0; // desc value; 0 = pipeline's
	uint32_t              subgroup_size_used          = 0; // declared, or required when 0
	uint32_t              subgroup_size_required      = kVisibilityRequiredSubgroupSize;
	uint32_t              chunk_count                 = 0; // VisibilityChunkCount(count)

	bool subgroup_proven                = false;
	bool live_nan_screened_proven       = false; // desc flag echo (the actual gate)
	bool live_source_proven             = false;
	bool count_source_proven            = false;
	bool count_within_candidate_capacity = false;
	bool count_within_mask_capacity      = false;
	bool count_within_output_capacity    = false;
	bool count_proven                    = false; // ValidateVisibilityCount aggregate
	bool offsets_word_aligned            = false;
	bool offsets_record_aligned          = false;
	bool buffers_present                 = false;
	bool offset_no_overflow              = false;
	bool header_count_in_range           = false;
	bool header_merged_in_range          = false;
	bool ranges_disjoint                 = false;

	bool     live_mask_popcount_valid      = false;
	uint32_t live_mask_popcount            = 0;
	bool     live_nan_screen_valid         = false;
	bool     any_live_nan                  = false;
	int64_t  first_live_nan_candidate      = -1;
	uint32_t first_live_nan_component      = 0xffffffffu; // valid iff first_live_nan_candidate >= 0
	uint32_t live_nan_record_count         = 0;
	uint32_t live_nan_component_count      = 0;
};

// ExplainVisibilityDesc is ValidateVisibilityDesc plus the evidence
// above; ValidateVisibilityDescEx is an alias with the same semantics.
[[nodiscard]] VisibilityDescEvidence ExplainVisibilityDesc(const VisibilityDesc& desc,
                                                           const uint32_t* live_words = nullptr,
                                                           const uint32_t* candidates = nullptr) noexcept;
[[nodiscard]] VisibilityDescEvidence ValidateVisibilityDescEx(const VisibilityDesc& desc,
                                                              const uint32_t* live_words = nullptr,
                                                              const uint32_t* candidates = nullptr) noexcept;

struct VisibilityPipeline {
	VkDescriptorSetLayout set_layout    = VK_NULL_HANDLE;
	VkPipelineLayout      layout        = VK_NULL_HANDLE;
	VkPipeline            pipeline      = VK_NULL_HANDLE;
	uint32_t              subgroup_size = 0;
	[[nodiscard]] bool valid() const noexcept {
		return set_layout != VK_NULL_HANDLE && layout != VK_NULL_HANDLE && pipeline != VK_NULL_HANDLE &&
		       subgroup_size == kVisibilityRequiredSubgroupSize;
	}
};

struct VisibilityPipelineResult {
	bool                 ok       = false;
	VisibilityPipeline   value{};
	BackendError         error    = BackendError::Ok;
	VkResult             vk_result = VK_SUCCESS;
	std::string          message;
	[[nodiscard]] explicit operator bool() const noexcept { return ok; }
};

// Creates the standalone pipeline (own layout: set0 bindings 0..3, one
// 32-byte COMPUTE push range) from the embedded visibility SPIR-V via
// the injected dispatch table, mirroring CreatePrefixScanPipeline.
// Fails (recording nothing) unless subgroup_size == 64. The device
// must support the subgroup extensions compiled into visibility.comp
// including float subgroup ops being absent by design: the shader
// uses ballot/shuffle only, with integer-key min/max, so no float
// atomic feature is required (see VISIBILITY.md on OpAtomicFMin/Max).
[[nodiscard]] VisibilityPipelineResult CreateVisibilityPipeline(VkDevice device, const VulkanDispatch& dispatch,
                                                                uint32_t subgroup_size,
                                                                VkPipelineCache pipeline_cache = VK_NULL_HANDLE);
void DestroyVisibilityPipeline(VkDevice device, const VulkanDispatch& dispatch,
                               VisibilityPipeline& pipeline) noexcept;

// Minimal record function. Validates EVERYTHING before recording
// anything; on any failure returns false, stores the reason in
// *reject_out when non-null, records nothing, and the caller must fall
// back to the guest shader. On success records [pre-barrier] bind
// pipeline, bind set 0, push constants, dispatch(1,1,1) and returns
// true -- including for count==0, whose dispatch writes only the
// header (count 0, sentinel merged AABB). The single workgroup loops
// over chunks internally, so the grid is always (1,1,1). The caller
// owns the post-dispatch barrier for its next consumer.
[[nodiscard]] bool RecordVisibilityCompact(VkCommandBuffer cmd, const VulkanDispatch& dispatch,
                                           const VisibilityPipeline& pipeline, VkDescriptorSet set,
                                           const VisibilityDesc& desc,
                                           VisibilityReject* reject_out = nullptr) noexcept;

[[nodiscard]] const char* VisibilityRejectName(VisibilityReject reject) noexcept;
[[nodiscard]] const char* VisibilityCountSourceName(VisibilityCountSource source) noexcept;
[[nodiscard]] const char* VisibilityLiveSourceName(VisibilityLiveSource source) noexcept;

// Host-side models (no Vulkan), used by the offline differential test
// and available to the integrator for shadow checks. Both are pure
// functions of the staged arrays: on any unproven input (null,
// over-capacity, live NaN) they return false and write nothing.
// GuestReference is the sequential guest-semantics formulation (scan
// in candidate order, fold each live record in order). NativeHostModel
// mirrors visibility.comp (64-chunks, ballot popcount, shuffle-up
// exclusive prefix per chunk, shuffle-xor butterfly reduction per
// chunk folded into an accumulator, lane-0 header write). For every
// input both accept, their output records, count and merged bits are
// identical; dead records' contents never influence any output.
struct VisibilityHostInput {
	const uint32_t* candidates             = nullptr; // 6 * candidate_count words
	const uint32_t* live_words             = nullptr; // candidate_count words
	uint32_t        candidate_count        = 0;
	uint32_t*       out_records            = nullptr; // output_capacity_records * 6 words
	uint32_t        output_capacity_records = 0;
	uint32_t*       header_count           = nullptr; // written on success
	uint32_t*       merged_out             = nullptr; // 6 words, written on success
};

[[nodiscard]] bool VisibilityGuestReference(const VisibilityHostInput& in) noexcept;
[[nodiscard]] bool VisibilityNativeHostModel(const VisibilityHostInput& in) noexcept;

// Pure host layout probe over a raw staged-candidate word dump (e.g.
// the hook's downloaded S words): classifies one slot-layout hypothesis
// without Vulkan, allocation, or any recording decision. The default
// layout is the hook hypothesis above; alternate stride/offsets can be
// probed against the same dump to derive the real layout from s-dump
// evidence before any consumer trusts it. Semantics mirror the hook
// scan exactly: a slot is a sentinel iff its sentinel word is 30 or
// 0xffffffff; a slot terminates the scan iff it is a sentinel AND its
// record is the {+inf,+inf,+inf,-inf,-inf,-inf} identity; the candidate
// count is the terminator slot index; a candidate is live iff its slot
// is not a sentinel. Invalid layout (stride too small for the record,
// sentinel/record offsets out of range or overlapping) and a null
// buffer with nonzero word_count are reported, never clamped.
enum class VisibilitySlotLayoutClass : uint8_t {
	InvalidInput = 0,
	InvalidLayout,
	NoCompleteSlot,
	NoTerminator,
	Terminated,
};

struct VisibilitySlotLayout {
	uint32_t stride_words          = kVisibilitySlotWords;
	uint32_t sentinel_word_offset  = kVisibilitySlotSentinelWordOffset;
	uint32_t record_word_offset    = kVisibilitySlotRecordWordOffset;
};

struct VisibilitySlotProbe {
	VisibilitySlotLayoutClass classification = VisibilitySlotLayoutClass::InvalidInput;
	bool     terminated                = false; // classification == Terminated
	int64_t  terminator_slot           = -1;    // == candidate_count when terminated
	uint32_t candidate_count           = 0;     // slots before terminator (all complete slots if none)
	uint32_t live_popcount             = 0;     // non-sentinel candidates counted above
	uint32_t sentinel_popcount         = 0;     // sentinel (dead) candidates counted above
	uint32_t slots_scanned             = 0;     // complete slots examined, incl. terminator
	uint32_t trailing_words            = 0;     // words after the last complete slot (valid layout only)
	bool     first_slot_present        = false;
	uint32_t first_slot_sentinel_word  = 0;     // sentinel word of slot 0 (valid iff first_slot_present)
	bool     first_slot_is_sentinel    = false;
	bool     first_slot_is_live        = false; // present and not a sentinel
	bool     any_live_nan              = false;
	int64_t  first_live_nan_slot       = -1;
	uint32_t first_live_nan_component  = 0xffffffffu; // valid iff first_live_nan_slot >= 0
	uint32_t live_nan_record_count     = 0;
	uint32_t live_nan_component_count  = 0;
};

[[nodiscard]] VisibilitySlotProbe ProbeVisibilitySlotLayout(const uint32_t* words, uint32_t word_count,
                                                            const VisibilitySlotLayout& layout = {}) noexcept;
[[nodiscard]] const char* VisibilitySlotLayoutClassName(VisibilitySlotLayoutClass classification) noexcept;

// IEEE-order key helpers shared by the models (and the exact predicate
// the GLSL order_key implements): keys order -inf < finite < +inf
// with -0 < +0 and denormals in magnitude order. NaN bits also get a
// key, but NaN inputs are rejected by the models above, never ordered.
[[nodiscard]] constexpr uint32_t VisibilityOrderKey(uint32_t bits) noexcept {
	return (bits & 0x80000000u) != 0 ? ~bits : bits ^ 0x80000000u;
}
[[nodiscard]] constexpr uint32_t VisibilityMinBits(uint32_t a, uint32_t b) noexcept {
	return VisibilityOrderKey(a) <= VisibilityOrderKey(b) ? a : b;
}
[[nodiscard]] constexpr uint32_t VisibilityMaxBits(uint32_t a, uint32_t b) noexcept {
	return VisibilityOrderKey(a) >= VisibilityOrderKey(b) ? a : b;
}
[[nodiscard]] constexpr bool VisibilityIsNaNBits(uint32_t bits) noexcept {
	return (bits & 0x7f800000u) == 0x7f800000u && (bits & 0x007fffffu) != 0;
}

} // namespace Libs::Graphics::NativeBackend
