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

} // namespace Libs::Graphics::NativeBackend
