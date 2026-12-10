#include "graphics/native_backend/argsGen.h"

#include "graphics/native_backend/backend/argsGenShaders.h"

#include <array>
#include <utility>

namespace Libs::Graphics::NativeBackend {
namespace {

constexpr uint32_t kSpirVMagic = 0x07230203u;

struct RoleRange {
	VkBuffer   buffer = VK_NULL_HANDLE;
	uint64_t   begin  = 0; // words, relative to the buffer base
	uint64_t   end    = 0; // exclusive
	bool       present = false;
	ArgsGenRole role   = ArgsGenRole::None;
};

bool SetReject(ArgsGenReject* out, ArgsGenReject reject) noexcept {
	if (out != nullptr) *out = reject;
	return false;
}

ArgsGenPipelineResult FailPipe(BackendError error, std::string message, VkResult vk = VK_SUCCESS) {
	ArgsGenPipelineResult result;
	result.ok        = false;
	result.error     = error;
	result.vk_result = vk;
	result.message   = std::move(message);
	return result;
}

bool CreateDispatchComplete(const VulkanDispatch& d) noexcept {
	return d.create_shader_module != nullptr && d.destroy_shader_module != nullptr &&
	       d.create_descriptor_set_layout != nullptr && d.destroy_descriptor_set_layout != nullptr &&
	       d.create_pipeline_layout != nullptr && d.destroy_pipeline_layout != nullptr &&
	       d.create_compute_pipelines != nullptr && d.destroy_pipeline != nullptr;
}

bool OffsetToWords(VkDeviceSize byte_offset, uint32_t& words_out) noexcept {
	if ((byte_offset & 3u) != 0) return false;
	const uint64_t words = byte_offset / sizeof(uint32_t);
	if (words > 0xffffffffull) return false;
	words_out = static_cast<uint32_t>(words);
	return true;
}

// Highest counter word index (relative index) the enabled writes read,
// or UINT32_MAX sentinel via `any` when nothing reads counters. Mirrors
// the conditional reads in argsGen.comp exactly.
void AccessedCounterWords(const ArgsGenDesc& desc, bool& need_lo_word, bool& need_hi_word,
                          bool& need_draw_word, uint32_t& draw_word_index_out) noexcept {
	need_lo_word         = desc.write_lo || (desc.write_draw && desc.draw_count_word_index == kArgsGenCounterWordLo);
	need_hi_word         = desc.write_hi || (desc.write_draw && desc.draw_count_word_index == kArgsGenCounterWordHi);
	need_draw_word       = desc.write_draw && desc.draw_count_word_index != kArgsGenCounterWordLo &&
	                       desc.draw_count_word_index != kArgsGenCounterWordHi;
	draw_word_index_out  = desc.draw_count_word_index;
}

// Shared core of ValidateArgsGenDesc / ValidateArgsGenDescEx: identical
// checks in identical order to the legacy function (which now delegates
// here), additionally filling the evidence fields. Push order/ranges
// for the overlap screen mirror the legacy RoleRange computation.
ArgsGenValidationEvidence ValidateArgsGenDescCore(const ArgsGenDesc& desc) noexcept {
	ArgsGenValidationEvidence ev{};
	ev.write_lo            = desc.write_lo;
	ev.write_hi            = desc.write_hi;
	ev.write_draw          = desc.write_draw;
	ev.draw_apply_halving  = desc.draw_apply_halving;
	ev.draw_count_word_index = desc.draw_count_word_index;
	ev.flag_required_words       = 1;
	ev.dispatch_lo_required_words = desc.write_lo ? 1 : 0;
	ev.dispatch_hi_required_words = desc.write_hi ? 1 : 0;
	ev.draw_required_words       = desc.write_draw ? 4 : 0;
	ev.counter_capacity_words    = desc.counter_capacity_words;
	ev.flag_capacity_words       = desc.flag_capacity_words;
	ev.dispatch_lo_capacity_words = desc.dispatch_lo_capacity_words;
	ev.dispatch_hi_capacity_words = desc.dispatch_hi_capacity_words;
	ev.draw_capacity_words       = desc.draw_capacity_words;
	ev.counter_offset_bytes      = desc.counter_offset_bytes;
	ev.flag_offset_bytes         = desc.flag_offset_bytes;
	ev.dispatch_lo_offset_bytes  = desc.dispatch_lo_offset_bytes;
	ev.dispatch_hi_offset_bytes  = desc.dispatch_hi_offset_bytes;
	ev.draw_offset_bytes         = desc.draw_offset_bytes;
	ev.counter_offset_aligned     = (desc.counter_offset_bytes & 3u) == 0;
	ev.flag_offset_aligned        = (desc.flag_offset_bytes & 3u) == 0;
	ev.dispatch_lo_offset_aligned = (desc.dispatch_lo_offset_bytes & 3u) == 0;
	ev.dispatch_hi_offset_aligned = (desc.dispatch_hi_offset_bytes & 3u) == 0;
	ev.draw_offset_aligned        = (desc.draw_offset_bytes & 3u) == 0;
	ev.draw_offset_16byte_aligned = (desc.draw_offset_bytes & 15u) == 0;

	bool need_lo_word = false, need_hi_word = false, need_draw_word = false;
	uint32_t draw_word_index = 0;
	AccessedCounterWords(desc, need_lo_word, need_hi_word, need_draw_word, draw_word_index);
	ev.need_counter_word_lo   = need_lo_word;
	ev.need_counter_word_hi   = need_hi_word;
	ev.need_counter_word_draw = need_draw_word;

	const bool     reads_counters    = need_lo_word || need_hi_word || need_draw_word;
	uint32_t       max_accessed_index = 0;
	if (need_lo_word) max_accessed_index = kArgsGenCounterWordLo;
	if (need_hi_word && kArgsGenCounterWordHi > max_accessed_index) {
		max_accessed_index = kArgsGenCounterWordHi;
	}
	if (need_draw_word && draw_word_index > max_accessed_index) max_accessed_index = draw_word_index;
	ev.counter_required_words =
	    reads_counters ? (max_accessed_index == 0xffffffffu ? 0xffffffffu : max_accessed_index + 1u) : 0;

	uint32_t counter_words_off = 0, flag_words_off = 0, lo_words_off = 0, hi_words_off = 0, draw_words_off = 0;
	ev.counter_offset_words_valid = OffsetToWords(desc.counter_offset_bytes, counter_words_off);
	ev.flag_offset_words_valid = OffsetToWords(desc.flag_offset_bytes, flag_words_off);
	ev.dispatch_lo_offset_words_valid = OffsetToWords(desc.dispatch_lo_offset_bytes, lo_words_off);
	ev.dispatch_hi_offset_words_valid = OffsetToWords(desc.dispatch_hi_offset_bytes, hi_words_off);
	ev.draw_offset_words_valid = OffsetToWords(desc.draw_offset_bytes, draw_words_off);
	ev.counter_offset_words     = counter_words_off;
	ev.flag_offset_words        = flag_words_off;
	ev.dispatch_lo_offset_words = lo_words_off;
	ev.dispatch_hi_offset_words = hi_words_off;
	ev.draw_offset_words        = draw_words_off;

	const auto fail = [&ev](ArgsGenReject reject, ArgsGenValidationStage stage,
	                        ArgsGenRole role) noexcept -> ArgsGenValidationEvidence {
		ev.reject       = reject;
		ev.stage        = stage;
		ev.failing_role = role;
		return ev;
	};

	if (!desc.write_lo && !desc.write_hi && !desc.write_draw) {
		return fail(ArgsGenReject::InvalidArgument, ArgsGenValidationStage::InvalidArgument, ArgsGenRole::None);
	}

	// Alignment is required for every role the shader can touch, even
	// when its write is disabled (offsets are pushed unconditionally).
	// First failing offset in the legacy check order is reported.
	if (!ev.counter_offset_words_valid) {
		return fail(ArgsGenReject::MisalignedOffset, ArgsGenValidationStage::Alignment, ArgsGenRole::CounterBuffer);
	}
	if (!ev.flag_offset_words_valid) {
		return fail(ArgsGenReject::MisalignedOffset, ArgsGenValidationStage::Alignment, ArgsGenRole::FlagWord);
	}
	if (!ev.dispatch_lo_offset_words_valid) {
		return fail(ArgsGenReject::MisalignedOffset, ArgsGenValidationStage::Alignment, ArgsGenRole::DispatchLoWord);
	}
	if (!ev.dispatch_hi_offset_words_valid) {
		return fail(ArgsGenReject::MisalignedOffset, ArgsGenValidationStage::Alignment, ArgsGenRole::DispatchHiWord);
	}
	if (!ev.draw_offset_words_valid) {
		return fail(ArgsGenReject::MisalignedOffset, ArgsGenValidationStage::Alignment, ArgsGenRole::DrawRecord);
	}
	if (!ev.draw_offset_16byte_aligned) {
		return fail(ArgsGenReject::MisalignedOffset, ArgsGenValidationStage::Alignment, ArgsGenRole::DrawRecord);
	}

	if (reads_counters) {
		if (desc.counter_buffer == VK_NULL_HANDLE) {
			return fail(ArgsGenReject::NullBuffer, ArgsGenValidationStage::CounterBuffer, ArgsGenRole::CounterBuffer);
		}
		if (need_lo_word && desc.counter_capacity_words <= kArgsGenCounterWordLo) {
			return fail(ArgsGenReject::CounterWordOutOfRange, ArgsGenValidationStage::CounterCapacity,
			            ArgsGenRole::CounterWordLo);
		}
		if (need_hi_word && desc.counter_capacity_words <= kArgsGenCounterWordHi) {
			return fail(ArgsGenReject::CounterWordOutOfRange, ArgsGenValidationStage::CounterCapacity,
			            ArgsGenRole::CounterWordHi);
		}
		if (need_draw_word && static_cast<uint64_t>(draw_word_index) >= desc.counter_capacity_words) {
			return fail(ArgsGenReject::CounterWordOutOfRange, ArgsGenValidationStage::CounterCapacity,
			            ArgsGenRole::CounterWordDraw);
		}
		// The shader indexes counter_offset_words + word for every word
		// it reads; the highest such sum must stay inside u32. The
		// checked index is that true maximum (checked == max), so a
		// draw word below 4/5 can no longer mask an overflowing lo/hi
		// word. Reject-only tightening: in-range sums still pass.
		ev.counter_max_access_index_words =
		    static_cast<uint64_t>(counter_words_off) + max_accessed_index;
		ev.counter_checked_access_index_words = ev.counter_max_access_index_words;
		if (ev.counter_max_access_index_words > 0xffffffffull) {
			return fail(ArgsGenReject::OffsetOverflow, ArgsGenValidationStage::CounterOffsetOverflow,
			            ArgsGenRole::CounterBuffer);
		}
	}

	// The halving decision always reads the flag word on-device.
	if (desc.flag_buffer == VK_NULL_HANDLE) {
		return fail(ArgsGenReject::NullBuffer, ArgsGenValidationStage::FlagWord, ArgsGenRole::FlagWord);
	}
	if (desc.flag_capacity_words < 1) {
		return fail(ArgsGenReject::FlagWordOutOfRange, ArgsGenValidationStage::FlagWord, ArgsGenRole::FlagWord);
	}

	if (desc.write_lo) {
		if (desc.dispatch_lo_buffer == VK_NULL_HANDLE) {
			return fail(ArgsGenReject::NullBuffer, ArgsGenValidationStage::DispatchLo, ArgsGenRole::DispatchLoWord);
		}
		if (desc.dispatch_lo_capacity_words < 1) {
			return fail(ArgsGenReject::DispatchLoOutOfRange, ArgsGenValidationStage::DispatchLo,
			            ArgsGenRole::DispatchLoWord);
		}
	}
	if (desc.write_hi) {
		if (desc.dispatch_hi_buffer == VK_NULL_HANDLE) {
			return fail(ArgsGenReject::NullBuffer, ArgsGenValidationStage::DispatchHi, ArgsGenRole::DispatchHiWord);
		}
		if (desc.dispatch_hi_capacity_words < 1) {
			return fail(ArgsGenReject::DispatchHiOutOfRange, ArgsGenValidationStage::DispatchHi,
			            ArgsGenRole::DispatchHiWord);
		}
	}
	if (desc.write_draw) {
		if (desc.draw_buffer == VK_NULL_HANDLE) {
			return fail(ArgsGenReject::NullBuffer, ArgsGenValidationStage::DrawRecord, ArgsGenRole::DrawRecord);
		}
		if (desc.draw_capacity_words < 4) {
			return fail(ArgsGenReject::DrawRecordOutOfRange, ArgsGenValidationStage::DrawRecord,
			            ArgsGenRole::DrawRecord);
		}
	}

	// Aliasing: same VkBuffer in several roles is allowed only when the
	// accessed ranges are identical (the shader reads all inputs into
	// locals before storing) or disjoint. Partial overlap is rejected.
	std::array<RoleRange, 8> ranges{}; // <=3 counter words + flag + lo + hi + draw
	uint32_t range_count = 0;
	auto push_range = [&](VkBuffer buffer, uint32_t words_off, uint32_t length, ArgsGenRole role) {
		RoleRange& r      = ranges[range_count++];
		r.buffer          = buffer;
		r.begin           = words_off;
		r.end            = static_cast<uint64_t>(words_off) + length;
		r.present         = true;
		r.role            = role;
	};
	// Word-precise counter ranges: the shader touches only the words
	// its enabled writes need (4, 5, and/or the draw index).
	if (need_lo_word) push_range(desc.counter_buffer, counter_words_off + kArgsGenCounterWordLo, 1, ArgsGenRole::CounterWordLo);
	if (need_hi_word) push_range(desc.counter_buffer, counter_words_off + kArgsGenCounterWordHi, 1, ArgsGenRole::CounterWordHi);
	if (need_draw_word) push_range(desc.counter_buffer, counter_words_off + draw_word_index, 1, ArgsGenRole::CounterWordDraw);
	push_range(desc.flag_buffer, flag_words_off, 1, ArgsGenRole::FlagWord);
	if (desc.write_lo) push_range(desc.dispatch_lo_buffer, lo_words_off, 1, ArgsGenRole::DispatchLoWord);
	if (desc.write_hi) push_range(desc.dispatch_hi_buffer, hi_words_off, 1, ArgsGenRole::DispatchHiWord);
	if (desc.write_draw) push_range(desc.draw_buffer, draw_words_off, 4, ArgsGenRole::DrawRecord);
	for (uint32_t i = 0; i < range_count; ++i) {
		for (uint32_t j = i + 1; j < range_count; ++j) {
			if (ranges[i].buffer != ranges[j].buffer) continue;
			if (ranges[i].begin == ranges[j].begin && ranges[i].end == ranges[j].end) continue; // read-first safe
			if (ranges[i].begin < ranges[j].end && ranges[j].begin < ranges[i].end) {
				ev.overlap_role_a        = ranges[i].role;
				ev.overlap_role_b        = ranges[j].role;
				ev.overlap_a_begin_words = ranges[i].begin;
				ev.overlap_a_end_words   = ranges[i].end;
				ev.overlap_b_begin_words = ranges[j].begin;
				ev.overlap_b_end_words   = ranges[j].end;
				return fail(ArgsGenReject::PartialOverlap, ArgsGenValidationStage::PartialOverlap, ranges[j].role);
			}
		}
	}

	return ev;
}

} // namespace

ArgsGenReject ValidateArgsGenDesc(const ArgsGenDesc& desc) noexcept {
	return ValidateArgsGenDescCore(desc).reject;
}

ArgsGenValidationEvidence ValidateArgsGenDescEx(const ArgsGenDesc& desc) noexcept {
	return ValidateArgsGenDescCore(desc);
}

const char* ArgsGenRejectName(ArgsGenReject reject) noexcept {
	switch (reject) {
	case ArgsGenReject::None: return "none";
	case ArgsGenReject::InvalidArgument: return "invalid-argument";
	case ArgsGenReject::NullBuffer: return "null-buffer";
	case ArgsGenReject::MisalignedOffset: return "misaligned-offset";
	case ArgsGenReject::CounterWordOutOfRange: return "counter-word-out-of-range";
	case ArgsGenReject::FlagWordOutOfRange: return "flag-word-out-of-range";
	case ArgsGenReject::DispatchLoOutOfRange: return "dispatch-lo-out-of-range";
	case ArgsGenReject::DispatchHiOutOfRange: return "dispatch-hi-out-of-range";
	case ArgsGenReject::DrawRecordOutOfRange: return "draw-record-out-of-range";
	case ArgsGenReject::OffsetOverflow: return "offset-overflow";
	case ArgsGenReject::PartialOverlap: return "partial-overlap";
	}
	return "unknown";
}

const char* ArgsGenRoleName(ArgsGenRole role) noexcept {
	switch (role) {
	case ArgsGenRole::None: return "none";
	case ArgsGenRole::CounterBuffer: return "counter-buffer";
	case ArgsGenRole::CounterWordLo: return "counter-word-lo";
	case ArgsGenRole::CounterWordHi: return "counter-word-hi";
	case ArgsGenRole::CounterWordDraw: return "counter-word-draw";
	case ArgsGenRole::FlagWord: return "flag-word";
	case ArgsGenRole::DispatchLoWord: return "dispatch-lo-word";
	case ArgsGenRole::DispatchHiWord: return "dispatch-hi-word";
	case ArgsGenRole::DrawRecord: return "draw-record";
	}
	return "unknown";
}

const char* ArgsGenValidationStageName(ArgsGenValidationStage stage) noexcept {
	switch (stage) {
	case ArgsGenValidationStage::None: return "none";
	case ArgsGenValidationStage::InvalidArgument: return "invalid-argument";
	case ArgsGenValidationStage::Alignment: return "alignment";
	case ArgsGenValidationStage::CounterBuffer: return "counter-buffer";
	case ArgsGenValidationStage::CounterCapacity: return "counter-capacity";
	case ArgsGenValidationStage::CounterOffsetOverflow: return "counter-offset-overflow";
	case ArgsGenValidationStage::FlagWord: return "flag-word";
	case ArgsGenValidationStage::DispatchLo: return "dispatch-lo";
	case ArgsGenValidationStage::DispatchHi: return "dispatch-hi";
	case ArgsGenValidationStage::DrawRecord: return "draw-record";
	case ArgsGenValidationStage::PartialOverlap: return "partial-overlap";
	case ArgsGenValidationStage::RecordPreconditions: return "record-preconditions";
	}
	return "unknown";
}

bool ArgsGenGuestReference(const ArgsGenHostInputs& in, ArgsGenHostOutputs& out) noexcept {
	out = {};
	if (!in.write_lo && !in.write_hi && !in.write_draw) return false;
	// Literal guest d812: flag word from the SRT-indirected pointer,
	// halve iff bit0 set and bit1 clear; second word copied verbatim.
	const uint32_t flags  = in.flags;
	const bool     halve  = ((flags & 1u) != 0u) && ((flags & 2u) == 0u);
	if (in.write_lo) {
		if (in.counters == nullptr || in.counter_words <= kArgsGenCounterWordLo) return false;
		out.lo_written = true;
		out.lo         = halve ? (in.counters[kArgsGenCounterWordLo] >> 1u)
		                        : in.counters[kArgsGenCounterWordLo];
	}
	if (in.write_hi) {
		if (in.counters == nullptr || in.counter_words <= kArgsGenCounterWordHi) return false;
		out.hi_written = true;
		out.hi         = in.counters[kArgsGenCounterWordHi];
	}
	if (in.write_draw) {
		if (in.counters == nullptr || in.draw_count_word_index >= in.counter_words) return false;
		uint32_t count = in.counters[in.draw_count_word_index];
		if (in.draw_apply_halving && halve) count >>= 1u;
		out.draw_written = true;
		out.draw[0]      = count;
		out.draw[1]      = in.instances;
		out.draw[2]      = in.first_vertex;
		out.draw[3]      = in.first_instance;
	}
	return true;
}

bool ArgsGenHostModel(const ArgsGenHostInputs& in, ArgsGenHostOutputs& out) noexcept {
	out = {};
	// Mirror of argsGen.comp: conditional reads keyed on the enable
	// bits, read-all-before-write locals, draw count_word dispatch.
	const bool write_lo   = in.write_lo;
	const bool write_hi   = in.write_hi;
	const bool write_draw = in.write_draw;
	if (!write_lo && !write_hi && !write_draw) return false;
	if (in.counters == nullptr && (write_lo || write_hi || write_draw)) return false;

	uint32_t c_lo = 0, c_hi = 0, c_draw = 0;
	if (write_lo || (write_draw && in.draw_count_word_index == kArgsGenCounterWordLo)) {
		if (in.counter_words <= kArgsGenCounterWordLo) return false;
		c_lo = in.counters[kArgsGenCounterWordLo];
	}
	if (write_hi || (write_draw && in.draw_count_word_index == kArgsGenCounterWordHi)) {
		if (in.counter_words <= kArgsGenCounterWordHi) return false;
		c_hi = in.counters[kArgsGenCounterWordHi];
	}
	if (write_draw && in.draw_count_word_index != kArgsGenCounterWordLo &&
	    in.draw_count_word_index != kArgsGenCounterWordHi) {
		if (in.draw_count_word_index >= in.counter_words) return false;
		c_draw = in.counters[in.draw_count_word_index];
	}
	const bool halve = ArgsGenHalveCondition(in.flags) != 0;
	if (write_lo) {
		out.lo_written = true;
		out.lo         = halve ? (c_lo >> 1u) : c_lo;
	}
	if (write_hi) {
		out.hi_written = true;
		out.hi         = c_hi;
	}
	if (write_draw) {
		const uint32_t dw = in.draw_count_word_index == kArgsGenCounterWordLo    ? c_lo
		                    : in.draw_count_word_index == kArgsGenCounterWordHi ? c_hi
		                                                                        : c_draw;
		out.draw_written = true;
		out.draw[0]      = (in.draw_apply_halving && halve) ? (dw >> 1u) : dw;
		out.draw[1]      = in.instances;
		out.draw[2]      = in.first_vertex;
		out.draw[3]      = in.first_instance;
	}
	return true;
}

ArgsGenHostEvidence ArgsGenGuestReferenceEx(const ArgsGenHostInputs& in) noexcept {
	ArgsGenHostEvidence ev{};
	ev.flags                = in.flags;
	ev.halve_condition      = ArgsGenHalveCondition(in.flags);
	ev.counter_words        = in.counter_words;
	ev.counters_present     = in.counters != nullptr;
	ev.write_lo             = in.write_lo;
	ev.write_hi             = in.write_hi;
	ev.write_draw           = in.write_draw;
	ev.draw_apply_halving   = in.draw_apply_halving;
	ev.draw_count_word_index = in.draw_count_word_index;
	ev.need_counter_word_lo =
	    in.write_lo || (in.write_draw && in.draw_count_word_index == kArgsGenCounterWordLo);
	ev.need_counter_word_hi =
	    in.write_hi || (in.write_draw && in.draw_count_word_index == kArgsGenCounterWordHi);
	ev.need_counter_word_draw = in.write_draw && in.draw_count_word_index != kArgsGenCounterWordLo &&
	                            in.draw_count_word_index != kArgsGenCounterWordHi;
	// Staged sources actually read (null-guarded; values meaningful
	// only when the matching in_range flag is set).
	if (in.counters != nullptr) {
		if (ev.need_counter_word_lo && in.counter_words > kArgsGenCounterWordLo) {
			ev.counter_lo_in_range = true;
			ev.counter_lo_value    = in.counters[kArgsGenCounterWordLo];
		}
		if (ev.need_counter_word_hi && in.counter_words > kArgsGenCounterWordHi) {
			ev.counter_hi_in_range = true;
			ev.counter_hi_value    = in.counters[kArgsGenCounterWordHi];
		}
		if (in.write_draw && in.draw_count_word_index < in.counter_words) {
			ev.counter_draw_in_range = true;
			ev.counter_draw_value    = in.counters[in.draw_count_word_index];
		}
	}

	const auto fail = [&ev](ArgsGenReject reject, ArgsGenRole role) noexcept -> ArgsGenHostEvidence {
		ev.reject       = reject;
		ev.failing_role = role;
		ev.outputs      = {};
		return ev;
	};

	if (!in.write_lo && !in.write_hi && !in.write_draw) {
		return fail(ArgsGenReject::InvalidArgument, ArgsGenRole::None);
	}
	if (in.counters == nullptr) {
		const ArgsGenRole role = ev.need_counter_word_lo     ? ArgsGenRole::CounterWordLo
		                         : ev.need_counter_word_hi ? ArgsGenRole::CounterWordHi
		                                                    : ArgsGenRole::CounterWordDraw;
		return fail(ArgsGenReject::NullBuffer, role);
	}
	if (in.write_lo && !ev.counter_lo_in_range) {
		return fail(ArgsGenReject::CounterWordOutOfRange, ArgsGenRole::CounterWordLo);
	}
	if (in.write_hi && !ev.counter_hi_in_range) {
		return fail(ArgsGenReject::CounterWordOutOfRange, ArgsGenRole::CounterWordHi);
	}
	if (in.write_draw && !ev.counter_draw_in_range) {
		return fail(ArgsGenReject::CounterWordOutOfRange, ArgsGenRole::CounterWordDraw);
	}

	// All reads proven in-range: guest formulation (lo, hi, draw), all
	// inputs already staged above -- no partial outputs on failure.
	const bool halve = ev.halve_condition != 0;
	if (in.write_lo) {
		ev.outputs.lo_written = true;
		ev.outputs.lo         = halve ? (ev.counter_lo_value >> 1u) : ev.counter_lo_value;
	}
	if (in.write_hi) {
		ev.outputs.hi_written = true;
		ev.outputs.hi         = ev.counter_hi_value;
	}
	if (in.write_draw) {
		uint32_t count = ev.counter_draw_value;
		if (in.draw_apply_halving && halve) count >>= 1u;
		ev.outputs.draw_written = true;
		ev.outputs.draw[0]      = count;
		ev.outputs.draw[1]      = in.instances;
		ev.outputs.draw[2]      = in.first_vertex;
		ev.outputs.draw[3]      = in.first_instance;
	}
	ev.reject = ArgsGenReject::None;
	return ev;
}

ArgsGenDifferentialEvidence CheckArgsGenHostDifferential(const ArgsGenHostInputs& in) noexcept {
	ArgsGenDifferentialEvidence result{};
	result.guest        = ArgsGenGuestReferenceEx(in);
	result.guest_ok     = result.guest.ok();
	ArgsGenHostOutputs host_outputs{};
	result.host_model_ok = ArgsGenHostModel(in, host_outputs);
	// Normalize a refused side to empty outputs before comparing, so a
	// legacy partial fill can never masquerade as agreement.
	result.host_model_outputs = result.host_model_ok ? host_outputs : ArgsGenHostOutputs{};
	const ArgsGenHostOutputs guest_outputs = result.guest_ok ? result.guest.outputs : ArgsGenHostOutputs{};

	uint32_t mask = 0;
	if (guest_outputs.lo_written != result.host_model_outputs.lo_written ||
	    guest_outputs.lo != result.host_model_outputs.lo) {
		mask |= kArgsGenDiffMismatchLo;
	}
	if (guest_outputs.hi_written != result.host_model_outputs.hi_written ||
	    guest_outputs.hi != result.host_model_outputs.hi) {
		mask |= kArgsGenDiffMismatchHi;
	}
	if (guest_outputs.draw_written != result.host_model_outputs.draw_written ||
	    guest_outputs.draw[0] != result.host_model_outputs.draw[0]) {
		mask |= kArgsGenDiffMismatchDrawCount;
	}
	if (guest_outputs.draw_written && result.host_model_outputs.draw_written &&
	    (guest_outputs.draw[1] != result.host_model_outputs.draw[1] ||
	     guest_outputs.draw[2] != result.host_model_outputs.draw[2] ||
	     guest_outputs.draw[3] != result.host_model_outputs.draw[3])) {
		mask |= kArgsGenDiffMismatchDrawRest;
	}
	result.mismatch_mask = mask;
	result.outputs_match = (result.guest_ok == result.host_model_ok) && mask == 0;
	return result;
}

ArgsGenPipelineResult CreateArgsGenPipeline(VkDevice device, const VulkanDispatch& dispatch,
                                            VkPipelineCache pipeline_cache) {
	if (device == VK_NULL_HANDLE) {
		return FailPipe(BackendError::InvalidArgument, "CreateArgsGenPipeline: null VkDevice");
	}
	const std::span<const uint32_t> spirv(kArgsGenSpirV, kArgsGenSpirVCount);
	if (spirv.size() < 5 || spirv[0] != kSpirVMagic) {
		return FailPipe(BackendError::InvalidSpirV, "CreateArgsGenPipeline: embedded SPIR-V has bad header");
	}
	if (!CreateDispatchComplete(dispatch)) {
		return FailPipe(BackendError::MissingDispatch, "CreateArgsGenPipeline: incomplete Vulkan create dispatch");
	}

	ArgsGenPipeline created;

	std::array<VkDescriptorSetLayoutBinding, 5> bindings{};
	for (uint32_t i = 0; i < 5; ++i) {
		bindings[i].binding         = i;
		bindings[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[i].descriptorCount = 1;
		bindings[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
	}
	VkDescriptorSetLayoutCreateInfo set_info{};
	set_info.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	set_info.bindingCount = static_cast<uint32_t>(bindings.size());
	set_info.pBindings    = bindings.data();
	VkResult result = dispatch.create_descriptor_set_layout(device, &set_info, nullptr, &created.set_layout);
	if (result != VK_SUCCESS) {
		return FailPipe(BackendError::VulkanFailure, "CreateArgsGenPipeline: vkCreateDescriptorSetLayout failed",
		                result);
	}

	VkPushConstantRange push_range{};
	push_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	push_range.offset     = 0;
	push_range.size       = kArgsGenPushConstantSize;
	VkPipelineLayoutCreateInfo layout_info{};
	layout_info.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layout_info.setLayoutCount         = 1;
	layout_info.pSetLayouts            = &created.set_layout;
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges    = &push_range;
	result = dispatch.create_pipeline_layout(device, &layout_info, nullptr, &created.layout);
	if (result != VK_SUCCESS) {
		DestroyArgsGenPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateArgsGenPipeline: vkCreatePipelineLayout failed", result);
	}

	VkShaderModule module = VK_NULL_HANDLE;
	VkShaderModuleCreateInfo module_info{};
	module_info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	module_info.codeSize = spirv.size() * sizeof(uint32_t);
	module_info.pCode    = spirv.data();
	result               = dispatch.create_shader_module(device, &module_info, nullptr, &module);
	if (result != VK_SUCCESS) {
		if (module != VK_NULL_HANDLE) dispatch.destroy_shader_module(device, module, nullptr);
		DestroyArgsGenPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateArgsGenPipeline: vkCreateShaderModule failed", result);
	}

	VkPipelineShaderStageCreateInfo stage{};
	stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
	stage.module = module;
	stage.pName  = "main";
	VkComputePipelineCreateInfo pipeline_info{};
	pipeline_info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	pipeline_info.stage = stage;
	pipeline_info.layout = created.layout;
	result               = dispatch.create_compute_pipelines(device, pipeline_cache, 1, &pipeline_info, nullptr,
	                                                         &created.pipeline);
	dispatch.destroy_shader_module(device, module, nullptr);
	if (result != VK_SUCCESS) {
		DestroyArgsGenPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateArgsGenPipeline: vkCreateComputePipelines failed",
		                result);
	}

	ArgsGenPipelineResult out;
	out.ok    = true;
	out.value = created;
	return out;
}

void DestroyArgsGenPipeline(VkDevice device, const VulkanDispatch& dispatch,
                            ArgsGenPipeline& pipeline) noexcept {
	if (device == VK_NULL_HANDLE || !CreateDispatchComplete(dispatch)) {
		pipeline = {};
		return;
	}
	if (pipeline.pipeline != VK_NULL_HANDLE) dispatch.destroy_pipeline(device, pipeline.pipeline, nullptr);
	if (pipeline.layout != VK_NULL_HANDLE) dispatch.destroy_pipeline_layout(device, pipeline.layout, nullptr);
	if (pipeline.set_layout != VK_NULL_HANDLE) {
		dispatch.destroy_descriptor_set_layout(device, pipeline.set_layout, nullptr);
	}
	pipeline = {};
}

namespace {

// Shared core of RecordArgsGen / RecordArgsGenEx. Bodies and check
// order are the legacy RecordArgsGen ones; `evidence_out` (Ex only)
// is pre-filled from ValidateArgsGenDescEx so descriptor detail
// survives even a RecordPreconditions override of reject/stage.
bool RecordArgsGenImpl(VkCommandBuffer cmd, const VulkanDispatch& dispatch, const ArgsGenPipeline& pipeline,
                       VkDescriptorSet set, const ArgsGenDesc& desc, ArgsGenReject* reject_out,
                       ArgsGenValidationEvidence* evidence_out) noexcept {
	if (evidence_out != nullptr) *evidence_out = ValidateArgsGenDescEx(desc);
	const auto fail_record = [&](ArgsGenReject reject) noexcept -> bool {
		if (evidence_out != nullptr) {
			evidence_out->reject       = reject;
			evidence_out->stage        = ArgsGenValidationStage::RecordPreconditions;
			evidence_out->failing_role = ArgsGenRole::None;
		}
		return SetReject(reject_out, reject);
	};
	if (cmd == VK_NULL_HANDLE || set == VK_NULL_HANDLE || !pipeline.valid()) {
		return fail_record(ArgsGenReject::InvalidArgument);
	}
	const ArgsGenReject validation =
	    evidence_out != nullptr ? evidence_out->reject : ValidateArgsGenDesc(desc);
	if (validation != ArgsGenReject::None) return SetReject(reject_out, validation);

	if (dispatch.cmd_bind_pipeline == nullptr || dispatch.cmd_bind_descriptor_sets == nullptr ||
	    dispatch.cmd_push_constants == nullptr || dispatch.cmd_dispatch == nullptr ||
	    (desc.barrier_before && dispatch.cmd_pipeline_barrier == nullptr)) {
		return fail_record(ArgsGenReject::InvalidArgument);
	}

	uint32_t counter_words_off = 0, flag_words_off = 0, lo_words_off = 0, hi_words_off = 0, draw_words_off = 0;
	OffsetToWords(desc.counter_offset_bytes, counter_words_off);
	OffsetToWords(desc.flag_offset_bytes, flag_words_off);
	OffsetToWords(desc.dispatch_lo_offset_bytes, lo_words_off);
	OffsetToWords(desc.dispatch_hi_offset_bytes, hi_words_off);
	OffsetToWords(desc.draw_offset_bytes, draw_words_off);

	if (desc.barrier_before) {
		std::array<VkBufferMemoryBarrier, 5> barriers{};
		uint32_t barrier_count = 0;
		auto add_barrier = [&](VkBuffer buffer) {
			for (uint32_t i = 0; i < barrier_count; ++i) {
				if (barriers[i].buffer == buffer) return; // deduplicate aliased roles
			}
			VkBufferMemoryBarrier& barrier = barriers[barrier_count++];
			barrier.sType                  = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
			barrier.srcAccessMask          = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.dstAccessMask          = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
			barrier.srcQueueFamilyIndex    = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex    = VK_QUEUE_FAMILY_IGNORED;
			barrier.buffer                 = buffer;
			barrier.offset                 = 0;
			barrier.size                   = VK_WHOLE_SIZE;
		};
		if (desc.counter_buffer != VK_NULL_HANDLE) add_barrier(desc.counter_buffer);
		if (desc.flag_buffer != VK_NULL_HANDLE) add_barrier(desc.flag_buffer);
		if (desc.write_lo) add_barrier(desc.dispatch_lo_buffer);
		if (desc.write_hi) add_barrier(desc.dispatch_hi_buffer);
		if (desc.write_draw) add_barrier(desc.draw_buffer);
		dispatch.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, barrier_count, barriers.data(),
		                              0, nullptr);
	}

	uint32_t enables = 0;
	if (desc.write_lo) enables |= kArgsGenEnableWriteLo;
	if (desc.write_hi) enables |= kArgsGenEnableWriteHi;
	if (desc.write_draw) enables |= kArgsGenEnableWriteDraw;
	if (desc.draw_apply_halving) enables |= kArgsGenEnableDrawHalve;

	dispatch.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
	dispatch.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.layout, 0, 1, &set, 0, nullptr);
	const ArgsGenPushConstants push{counter_words_off,
	                                flag_words_off,
	                                lo_words_off,
	                                hi_words_off,
	                                draw_words_off,
	                                desc.draw_instances,
	                                desc.draw_first_vertex,
	                                desc.draw_first_instance,
	                                desc.draw_count_word_index,
	                                enables,
	                                0, 0, 0, 0, 0, 0};
	dispatch.cmd_push_constants(cmd, pipeline.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
	                            static_cast<uint32_t>(sizeof(push)), &push);
	dispatch.cmd_dispatch(cmd, 1, 1, 1);
	if (reject_out != nullptr) *reject_out = ArgsGenReject::None;
	return true;
}

} // namespace

bool RecordArgsGen(VkCommandBuffer cmd, const VulkanDispatch& dispatch, const ArgsGenPipeline& pipeline,
                   VkDescriptorSet set, const ArgsGenDesc& desc, ArgsGenReject* reject_out) noexcept {
	return RecordArgsGenImpl(cmd, dispatch, pipeline, set, desc, reject_out, nullptr);
}

bool RecordArgsGenEx(VkCommandBuffer cmd, const VulkanDispatch& dispatch, const ArgsGenPipeline& pipeline,
                     VkDescriptorSet set, const ArgsGenDesc& desc, ArgsGenReject* reject_out,
                     ArgsGenValidationEvidence* evidence_out) noexcept {
	return RecordArgsGenImpl(cmd, dispatch, pipeline, set, desc, reject_out, evidence_out);
}

} // namespace Libs::Graphics::NativeBackend
