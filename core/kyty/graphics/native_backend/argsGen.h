#pragma once

// L3-SUBSYS-1: native device-resident replacement for the indirect-args
// *finalization* stage of the family-dispatch producer chain. Full
// semantics recovery: docs/dev/experimental/l3/ARGSGEN_SEMANTICS.md.
//
// What the guest probes actually prove (seed-base-10, kyty_rt_probe):
//   * dfb61ebd7af68339 / af6ed931c440c2b1 (160x90-class direct) and
//     27eed256d4d993c7 (ComputeIndirect) are large sampling kernels that
//     share an atomic append tail: counter buffer C is incremented at
//     C[0] (ticket), C[C[0]-old] umax'd with 1, C[4] tickets 12-byte
//     appended records, and (dfb6/af6e only) C[5] tickets 8-byte records.
//     Their main bodies consume the count image (1c55d7dcf0bd821d) and
//     plane walks (01a41c887b7d7b42); they are NOT args generators and
//     must NOT be suppressed by this module.
//   * d812658aaf373e60 (40 words, loop-free, 1x1x1) is the args
//     finalizer: with F = flag word (*(SRT+4744) + 136),
//        out_lo[0] = (((F&1)!=0) && ((F&2)==0)) ? (in[4] >> 1) : in[4]
//        if (s6 != 0) out_hi[0] = in[5]
//     i.e. it halves the C[4] record count into the first indirect
//     dispatch-args word and copies the C[5] count into the second.
//   * bbaaaaa9e966055a reads the same flag bits and is a consumer
//     (image/LDS kernel), not a producer of args.
//   * NO probed shader writes a 16-byte {count,instances,first,
//     firstInstance} draw record. The healthy family-draw slot at guest
//     0x106c007b80 ({180,1,0,0}) therefore has no proven shader writer
//     (ENGINE_FUNCTIONS Rank 2: writer attribution still open). This
//     module's optional draw-record write packs
//     {count, instances, first_vertex, first_instance} where count is
//     read device-side from a counter word the INTEGRATOR selects and
//     the other three fields are host-proven constants supplied by the
//     integrator. Enabling it without that proof is a caller error;
//     the validation below cannot prove it for them.
//
// Native form: ONE compute dispatch, workgroup 64, lane 0 only. All
// inputs are loaded into locals before any store (the shader reads in
// counter/flag order), so roles may alias one VkBuffer when their
// accessed ranges are identical (read-first) -- partial overlaps are
// rejected. No guest-memory round-trip: counters and flags are read
// on-device; the host only supplies offsets/capacities/constants.
//
// Descriptor contract (same discipline as prefixScan.h): the integrator
// builds descriptor set 0 with bindings 0..4 covering each buffer from
// byte offset 0 (VK_WHOLE_SIZE or full size); subrange selection is by
// the push-constant word offsets, the single source of truth here.
// Capacities in ArgsGenDesc are WORDS available from the respective
// offset to the end of the real host buffer, derived by the integrator
// from real buffer byte sizes -- never from descriptor num_records
// unless stride-4 equality was captured.
//
// Verified bounds (master-plan Amendment 3): validation proves, from
// the supplied capacities alone, that every word the enabled writes
// cause the shader to touch is in range:
//   * word counter_offset+4   iff write_lo (or draw count word == 4)
//   * word counter_offset+5   iff write_hi (or draw count word == 5)
//   * word counter_offset+draw_count_word_index iff write_draw and
//     the index is neither 4 nor 5
//   * flag word at flag_offset always (the halving decision is made
//     on-device from it, exactly as in the guest kernel)
//   * one word at each dispatch offset, 4 words at the draw offset.
// Any u32 counter/flag VALUE is semantically handled (halving is a
// shift; flag bits other than 0/1 are ignored, as in the guest), so
// there is no value clamp and no arbitrary cap: out-of-capacity or
// misaligned/overflowing offsets return false and the caller falls
// back to the guest d812 dispatch. count==0 counters are valid input
// (guest produces 0) and are written through, never rejected.

#include "graphics/native_backend/backend/vulkanBackend.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace Libs::Graphics::NativeBackend {

inline constexpr uint64_t kArgsGenGuestFinalizerHash = 0xd812658aaf373e60ull;
inline constexpr uint32_t kArgsGenCounterWordLo        = 4; // C[4]: 12B-record append count
inline constexpr uint32_t kArgsGenCounterWordHi        = 5; // C[5]: 8B-record append count (dfb6/af6e)
inline constexpr uint32_t kArgsGenPushConstantSize     = 64;
inline constexpr uint32_t kArgsGenEnableWriteLo        = 1u << 0;
inline constexpr uint32_t kArgsGenEnableWriteHi        = 1u << 1;
inline constexpr uint32_t kArgsGenEnableWriteDraw      = 1u << 2;
inline constexpr uint32_t kArgsGenEnableDrawHalve      = 1u << 3;

enum class ArgsGenReject : uint8_t {
	None = 0,
	InvalidArgument,      // no writes enabled, or bad desc combinations
	NullBuffer,
	MisalignedOffset,     // any byte offset not 4-byte aligned; draw offset not 16-byte aligned
	CounterWordOutOfRange, // an accessed counter word exceeds counter capacity
	FlagWordOutOfRange,
	DispatchLoOutOfRange,
	DispatchHiOutOfRange,
	DrawRecordOutOfRange,
	OffsetOverflow,       // offset + access overflows u32 word space
	PartialOverlap,       // same VkBuffer, accessed ranges partially overlap
};

// Finer-grained identification for ArgsGenValidationEvidence /
// ArgsGenHostEvidence: which buffer role, counter word, or validation
// stage failed. ArgsGenReject alone cannot distinguish e.g. which
// offset was misaligned, which buffer was null, or which counter word
// (4, 5, or the draw index) was out of range.
enum class ArgsGenRole : uint8_t {
	None = 0,
	CounterBuffer,    // counter offset / null-buffer failures (offset shared by all counter words)
	CounterWordLo,    // accessed counter word kArgsGenCounterWordLo (C[4])
	CounterWordHi,    // accessed counter word kArgsGenCounterWordHi (C[5])
	CounterWordDraw,  // accessed counter word at draw_count_word_index (neither 4 nor 5)
	FlagWord,
	DispatchLoWord,
	DispatchHiWord,
	DrawRecord,
};

// Validation/record stages in the exact order ValidateArgsGenDesc (and
// RecordArgsGen) evaluate them: the first failing stage is the one
// reported in the evidence; every earlier stage passed.
enum class ArgsGenValidationStage : uint8_t {
	None = 0,
	InvalidArgument,       // no writes enabled
	Alignment,             // misaligned offset, or offset not expressible in u32 words
	CounterBuffer,         // counter buffer null while a counter word is read
	CounterCapacity,       // an accessed counter word exceeds counter capacity
	CounterOffsetOverflow, // counter word offset + accessed index overflows u32 word space
	FlagWord,              // flag buffer null, or flag capacity < 1
	DispatchLo,            // dispatch-lo buffer null, or capacity < 1
	DispatchHi,            // dispatch-hi buffer null, or capacity < 1
	DrawRecord,            // draw buffer null, or capacity < 4
	PartialOverlap,        // same VkBuffer, accessed ranges partially overlap
	RecordPreconditions,   // RecordArgsGenEx only: null cmd/set, invalid pipeline, incomplete dispatch
};

struct ArgsGenDesc {
	// Role 0: counter buffer (guest C; dfb6/af6e tail SRT s4+144, 27ee s4+80).
	VkBuffer     counter_buffer           = VK_NULL_HANDLE;
	VkDeviceSize counter_offset_bytes     = 0;
	uint32_t     counter_capacity_words   = 0; // words from counter_offset to buffer end
	// Role 1: flag buffer (guest *(SRT+4744) + 136 byte offset).
	VkBuffer     flag_buffer              = VK_NULL_HANDLE;
	VkDeviceSize flag_offset_bytes        = 0;
	uint32_t     flag_capacity_words      = 0;
	// Role 2: first indirect dispatch-args buffer (guest d812 out at SRT s4+32).
	VkBuffer     dispatch_lo_buffer       = VK_NULL_HANDLE;
	VkDeviceSize dispatch_lo_offset_bytes = 0;
	uint32_t     dispatch_lo_capacity_words = 0;
	// Role 3: second indirect dispatch-args buffer (guest d812 out at SRT s4+16).
	VkBuffer     dispatch_hi_buffer       = VK_NULL_HANDLE;
	VkDeviceSize dispatch_hi_offset_bytes = 0;
	uint32_t     dispatch_hi_capacity_words = 0;
	// Role 4: 16-byte draw-args records {count,instances,firstVertex,firstInstance}.
	VkBuffer     draw_buffer              = VK_NULL_HANDLE;
	VkDeviceSize draw_offset_bytes        = 0; // byte offset of record (record_index*16 + base)
	uint32_t     draw_capacity_words      = 0; // words from draw_offset to buffer end; >=4 if used

	bool         write_lo            = true;  // guest d812 main store (always in guest)
	bool         write_hi            = false; // guest d812 second store, gated there on s6 != 0
	bool         write_draw          = false; // optional draw-record pack (integrator-proven)
	bool         draw_apply_halving  = false; // apply the d812 halving to the draw count too
	uint32_t     draw_count_word_index = kArgsGenCounterWordLo; // relative to counter offset
	uint32_t     draw_instances      = 1;
	uint32_t     draw_first_vertex   = 0;
	uint32_t     draw_first_instance = 0;
	bool         barrier_before      = true;
};

struct ArgsGenPushConstants {
	uint32_t counter_offset_words    = 0;
	uint32_t flag_offset_words       = 0;
	uint32_t dispatch_lo_offset_words = 0;
	uint32_t dispatch_hi_offset_words = 0;
	uint32_t draw_offset_words       = 0;
	uint32_t instances               = 0;
	uint32_t first_vertex            = 0;
	uint32_t first_instance          = 0;
	uint32_t draw_count_word_index   = 0;
	uint32_t enables                 = 0;
	uint32_t reserved0               = 0;
	uint32_t reserved1               = 0;
	uint32_t reserved2               = 0;
	uint32_t reserved3               = 0;
	uint32_t reserved4               = 0;
	uint32_t reserved5               = 0;
};
static_assert(sizeof(ArgsGenPushConstants) == kArgsGenPushConstantSize);

// Pure capacity/alignment/overlap proof. Returns None iff recording the
// enabled writes is proven in-range. Never clamps.
[[nodiscard]] ArgsGenReject ValidateArgsGenDesc(const ArgsGenDesc& desc) noexcept;

[[nodiscard]] const char* ArgsGenRejectName(ArgsGenReject reject) noexcept;
[[nodiscard]] const char* ArgsGenRoleName(ArgsGenRole role) noexcept;
[[nodiscard]] const char* ArgsGenValidationStageName(ArgsGenValidationStage stage) noexcept;

// Per-validation proof detail for ValidateArgsGenDescEx / RecordArgsGenEx,
// so a consumer hook can log WHY the native replacement did or did not
// fire (which screen, which role, supplied-vs-required capacities)
// without re-deriving it from the descriptor. Guaranteed consistent
// with ValidateArgsGenDesc: `reject` is exactly its return value (for
// RecordArgsGenEx, `reject`/`stage` are overridden to RecordPreconditions
// when recording itself is impossible, while the descriptor fields
// below still describe the descriptor).
//
// No counter/flag VALUES appear here by design: validation sees only
// VkBuffer handles + capacities and never reads device memory. Staged
// host-side values are in ArgsGenHostEvidence. Raw screen inputs
// (capacities, alignment booleans, offsets) are populated for every
// role regardless of stage; `*_offset_words` fields are meaningful
// only when the matching `*_offset_words_valid` is true. The u32
// offset-overflow screen checks counter_offset_words + the TRUE
// highest accessed counter index (see
// counter_checked_access_index_words /
// counter_max_access_index_words, which are equal): a draw word
// with index < 4 read alongside lo/hi words does not mask them.
struct ArgsGenValidationEvidence {
	ArgsGenReject          reject       = ArgsGenReject::None;
	ArgsGenValidationStage stage        = ArgsGenValidationStage::None;
	ArgsGenRole            failing_role = ArgsGenRole::None; // role of the first failing check
	// Partial-overlap detail; meaningful iff stage == PartialOverlap.
	// Ranges are word ranges from the buffer base, in the push order
	// counter lo, counter hi, counter draw, flag, lo, hi, draw.
	ArgsGenRole overlap_role_a        = ArgsGenRole::None;
	ArgsGenRole overlap_role_b        = ArgsGenRole::None;
	uint64_t    overlap_a_begin_words = 0;
	uint64_t    overlap_a_end_words   = 0;
	uint64_t    overlap_b_begin_words = 0;
	uint64_t    overlap_b_end_words   = 0;
	// Enables and the counter words (count sources) they read.
	bool     write_lo                = false;
	bool     write_hi                = false;
	bool     write_draw              = false;
	bool     draw_apply_halving      = false;
	bool     need_counter_word_lo    = false;
	bool     need_counter_word_hi    = false;
	bool     need_counter_word_draw  = false;
	uint32_t draw_count_word_index   = kArgsGenCounterWordLo;
	// Required vs supplied word counts (required is 0 for a disabled
	// write; flag is always required because the shader always reads
	// it; counter_required_words is max accessed index + 1 saturating
	// at UINT32_MAX, or 0 when no counter word is read).
	uint32_t counter_required_words    = 0;
	uint32_t flag_required_words       = 1;
	uint32_t dispatch_lo_required_words = 0;
	uint32_t dispatch_hi_required_words = 0;
	uint32_t draw_required_words       = 0;
	uint32_t counter_capacity_words    = 0;
	uint32_t flag_capacity_words       = 0;
	uint32_t dispatch_lo_capacity_words = 0;
	uint32_t dispatch_hi_capacity_words = 0;
	uint32_t draw_capacity_words       = 0;
	// Offset screens. Alignment is evaluated for every role (offsets
	// are pushed unconditionally), even disabled writes. An offset is
	// words-valid iff it is 4-byte aligned and fits in u32 words --
	// the same conjunction the legacy OffsetToWords check folds into
	// MisalignedOffset. draw_offset_16byte_aligned is the separate
	// second alignment screen for the draw record.
	VkDeviceSize counter_offset_bytes    = 0;
	VkDeviceSize flag_offset_bytes       = 0;
	VkDeviceSize dispatch_lo_offset_bytes = 0;
	VkDeviceSize dispatch_hi_offset_bytes = 0;
	VkDeviceSize draw_offset_bytes       = 0;
	bool counter_offset_aligned       = false;
	bool flag_offset_aligned          = false;
	bool dispatch_lo_offset_aligned   = false;
	bool dispatch_hi_offset_aligned   = false;
	bool draw_offset_aligned          = false;
	bool draw_offset_16byte_aligned   = false;
	bool counter_offset_words_valid   = false;
	bool flag_offset_words_valid      = false;
	bool dispatch_lo_offset_words_valid = false;
	bool dispatch_hi_offset_words_valid = false;
	bool draw_offset_words_valid      = false;
	uint32_t counter_offset_words    = 0;
	uint32_t flag_offset_words       = 0;
	uint32_t dispatch_lo_offset_words = 0;
	uint32_t dispatch_hi_offset_words = 0;
	uint32_t draw_offset_words       = 0;
	// Counter offset-overflow screen inputs (u64 sums, meaningful iff
	// counter_offset_words_valid && a counter word is read): both are
	// counter_offset_words + the true highest accessed counter index
	// (checked == max; see struct comment).
	uint64_t counter_checked_access_index_words = 0;
	uint64_t counter_max_access_index_words     = 0;

	[[nodiscard]] bool ok() const noexcept { return reject == ArgsGenReject::None; }
	[[nodiscard]] explicit operator bool() const noexcept { return ok(); }
};

// Same proof as ValidateArgsGenDesc, plus the evidence above. The
// legacy function is a thin wrapper over the same core, so the two
// can never disagree on `reject`.
[[nodiscard]] ArgsGenValidationEvidence ValidateArgsGenDescEx(const ArgsGenDesc& desc) noexcept;

[[nodiscard]] constexpr uint32_t ArgsGenHalveCondition(uint32_t flags) noexcept {
	return (((flags & 1u) != 0u) && ((flags & 2u) == 0u)) ? 1u : 0u;
}

// Host-side models (no Vulkan). ArgsGenGuestReference is the literal
// guest d812 formulation (plus the documented optional draw pack);
// ArgsGenHostModel mirrors argsGen.comp's enable/conditional-read
// formulation. Used by the offline differential test in /tmp/opencode.
struct ArgsGenHostInputs {
	const uint32_t* counters           = nullptr; // counter words from counter_offset
	uint32_t        counter_words      = 0;
	uint32_t        flags              = 0;
	bool            write_lo           = true;
	bool            write_hi           = false;
	bool            write_draw         = false;
	bool            draw_apply_halving = false;
	uint32_t        draw_count_word_index = kArgsGenCounterWordLo;
	uint32_t        instances          = 1;
	uint32_t        first_vertex       = 0;
	uint32_t        first_instance     = 0;
};

struct ArgsGenHostOutputs {
	bool     lo_written = false;
	uint32_t lo         = 0;
	bool     hi_written = false;
	uint32_t hi         = 0;
	bool     draw_written = false;
	uint32_t draw[4]      = {0, 0, 0, 0}; // {count, instances, firstVertex, firstInstance}
};

// Returns false (writing nothing to *out) iff an enabled write would
// read a counter word outside [0, counter_words) -- the host-model
// mirror of ValidateArgsGenDesc's capacity proof.
[[nodiscard]] bool ArgsGenGuestReference(const ArgsGenHostInputs& in, ArgsGenHostOutputs& out) noexcept;
[[nodiscard]] bool ArgsGenHostModel(const ArgsGenHostInputs& in, ArgsGenHostOutputs& out) noexcept;

// Pure host-side reference with proof detail: given staged counter
// words + flag in host memory (e.g. read back from a shadow arena),
// compute the expected d812 output words entirely on the host, for
// differential testing against GPU native/guest outputs. No Vulkan
// calls; clearly separate from the GPU record path. Unlike the legacy
// bool pair above (which may leave partially filled outputs on
// failure), this formulation is all-or-nothing: on !ok(), `outputs`
// is empty. `reject` reuses the ArgsGenReject vocabulary (counters ==
// nullptr while a word is read -> NullBuffer; index >= counter_words
// -> CounterWordOutOfRange; no writes enabled -> InvalidArgument).
//
// Value screens: counters/flags are u32 words end to end -- there is
// no float path in d812 or argsGen.comp, so a NaN screen is vacuous:
// every u32 value (0, odd, UINT32_MAX) is handled by the shift below
// and never clamped or rejected (integer_value_screen_passed is true
// by construction for all inputs). Host indices are relative and
// compared directly with no offset addition, so the index-overflow
// screen likewise passes by construction. Per-source values are the
// staged words actually read (`counter_draw_value` aliases the lo/hi
// value when draw_count_word_index is 4/5); a *_value field is
// meaningful only when its *_in_range flag is true.
struct ArgsGenHostEvidence {
	ArgsGenReject reject       = ArgsGenReject::InvalidArgument;
	ArgsGenRole   failing_role = ArgsGenRole::None;
	uint32_t      flags              = 0;
	uint32_t      halve_condition    = 0; // ArgsGenHalveCondition(flags)
	uint32_t      counter_words      = 0; // staged window size
	bool          counters_present   = false;
	bool          write_lo           = false;
	bool          write_hi           = false;
	bool          write_draw         = false;
	bool          draw_apply_halving = false;
	uint32_t      draw_count_word_index = kArgsGenCounterWordLo;
	bool          need_counter_word_lo   = false;
	bool          need_counter_word_hi   = false;
	bool          need_counter_word_draw = false;
	bool          counter_lo_in_range    = false;
	uint32_t      counter_lo_value       = 0; // staged counters[kArgsGenCounterWordLo]
	bool          counter_hi_in_range    = false;
	uint32_t      counter_hi_value       = 0; // staged counters[kArgsGenCounterWordHi]
	bool          counter_draw_in_range  = false;
	uint32_t      counter_draw_value     = 0; // staged counters[draw_count_word_index]
	bool          integer_value_screen_passed = true;  // u32-only domain; no NaN/inf path exists
	bool          index_overflow_screen_passed = true; // relative indices, no addition to overflow
	ArgsGenHostOutputs outputs{};

	[[nodiscard]] bool ok() const noexcept { return reject == ArgsGenReject::None; }
	[[nodiscard]] explicit operator bool() const noexcept { return ok(); }
};

// Expected d812 output for staged host words, with evidence. Succeeds
// (reject == None) iff ArgsGenGuestReference would; never writes
// device memory and never touches Vulkan state.
[[nodiscard]] ArgsGenHostEvidence ArgsGenGuestReferenceEx(const ArgsGenHostInputs& in) noexcept;

// Field-wise mismatch bits for ArgsGenDifferentialEvidence.
inline constexpr uint32_t kArgsGenDiffMismatchLo        = 1u << 0;
inline constexpr uint32_t kArgsGenDiffMismatchHi        = 1u << 1;
inline constexpr uint32_t kArgsGenDiffMismatchDrawCount = 1u << 2;
inline constexpr uint32_t kArgsGenDiffMismatchDrawRest  = 1u << 3; // instances/firstVertex/firstInstance

// Differential checker over the host pair: runs the literal guest
// reference (ArgsGenGuestReferenceEx, as `guest`) against the shader
// mirror (legacy ArgsGenHostModel), normalizing a refused side's
// outputs to empty, and reports which output fields disagreed.
// ok() means the two formulations agree -- both refused for the same
// staged input, or both produced identical outputs; check guest_ok /
// host_model_ok separately before comparing values.
struct ArgsGenDifferentialEvidence {
	bool                guest_ok          = false;
	bool                host_model_ok     = false;
	bool                outputs_match     = false;
	uint32_t            mismatch_mask     = 0; // kArgsGenDiffMismatch* bits
	ArgsGenHostEvidence guest{};               // expected output + proof detail
	ArgsGenHostOutputs  host_model_outputs{};  // empty when host_model_ok is false

	[[nodiscard]] bool ok() const noexcept { return guest_ok == host_model_ok && outputs_match; }
	[[nodiscard]] explicit operator bool() const noexcept { return ok(); }
};

[[nodiscard]] ArgsGenDifferentialEvidence CheckArgsGenHostDifferential(const ArgsGenHostInputs& in) noexcept;

struct ArgsGenPipeline {
	VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
	VkPipelineLayout      layout     = VK_NULL_HANDLE;
	VkPipeline            pipeline   = VK_NULL_HANDLE;
	[[nodiscard]] bool valid() const noexcept {
		return set_layout != VK_NULL_HANDLE && layout != VK_NULL_HANDLE && pipeline != VK_NULL_HANDLE;
	}
};

struct ArgsGenPipelineResult {
	bool               ok        = false;
	ArgsGenPipeline    value{};
	BackendError       error     = BackendError::Ok;
	VkResult           vk_result = VK_SUCCESS;
	std::string        message;
	[[nodiscard]] explicit operator bool() const noexcept { return ok; }
};

// Creates the standalone pipeline (own layout: set0 bindings 0..4, one
// 64-byte COMPUTE push range) from the embedded argsGen SPIR-V via the
// injected dispatch table, mirroring CreatePrefixScanPipeline.
[[nodiscard]] ArgsGenPipelineResult CreateArgsGenPipeline(VkDevice device, const VulkanDispatch& dispatch,
                                                          VkPipelineCache pipeline_cache = VK_NULL_HANDLE);
void DestroyArgsGenPipeline(VkDevice device, const VulkanDispatch& dispatch,
                            ArgsGenPipeline& pipeline) noexcept;

// Minimal record function. Validates EVERYTHING before recording
// anything; on any failure returns false, stores the reason in
// *reject_out when non-null, records nothing, and the caller must fall
// back to the guest d812 dispatch. On success records
// [pre-barrier] bind pipeline, bind set 0, push constants,
// dispatch(1,1,1) and returns true. Buffers for disabled writes may be
// null (their capacities are then ignored); buffers for enabled writes
// must be non-null. The caller owns the post-dispatch barrier for its
// next consumer, exactly as with any compute dispatch it records.
[[nodiscard]] bool RecordArgsGen(VkCommandBuffer cmd, const VulkanDispatch& dispatch,
                                 const ArgsGenPipeline& pipeline, VkDescriptorSet set,
                                 const ArgsGenDesc& desc, ArgsGenReject* reject_out = nullptr) noexcept;

// RecordArgsGen with full validation evidence for the failure (or the
// proof, on success) in *evidence_out when non-null: which screen and
// role rejected, supplied-vs-required capacities, offset screens.
// Same recording behavior as RecordArgsGen (which delegates to the
// same core); on a RecordPreconditions failure the descriptor fields
// are still populated but reject/stage describe the recording
// precondition, not the descriptor.
[[nodiscard]] bool RecordArgsGenEx(VkCommandBuffer cmd, const VulkanDispatch& dispatch,
                                   const ArgsGenPipeline& pipeline, VkDescriptorSet set,
                                   const ArgsGenDesc& desc, ArgsGenReject* reject_out,
                                   ArgsGenValidationEvidence* evidence_out) noexcept;

} // namespace Libs::Graphics::NativeBackend
