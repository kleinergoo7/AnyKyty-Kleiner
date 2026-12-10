// Host-only regression test for the native_backend_args_gen native module (GPU-free, no
// Vulkan device; fake VkBuffer handles / dispatch as in the original
// offline differential test this file was ported from in-tree).
// Guarded by NATIVE_BACKEND_ARGS_GEN_TEST_MAIN: core/kyty/CMakeLists.txt globs graphics/**/*.cpp
// into kyty_gpu, so without the guard this TU would add a main() there.
// The standalone tests/CMakeLists.txt defines the macro for this target.

#ifdef NATIVE_BACKEND_ARGS_GEN_TEST_MAIN

// Host differential test: guest d812 reference vs native argsGen model.
// Build via the standalone tests/CMakeLists.txt target
// native_backend_args_gen_tests, or directly with g++ -std=c++20 -O2
// -I core/kyty -I 3rdparty/Vulkan-Headers/include plus argsGen.cpp.
#include "graphics/native_backend/argsGen.h"
#include "graphics/native_backend/backend/argsGenShaders.h"

#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

using namespace Libs::Graphics::NativeBackend;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, ...) do { if (cond) { ++g_pass; } else { ++g_fail; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

static bool Same(const ArgsGenHostOutputs& a, const ArgsGenHostOutputs& b) {
	return a.lo_written == b.lo_written && (!a.lo_written || a.lo == b.lo) &&
	       a.hi_written == b.hi_written && (!a.hi_written || a.hi == b.hi) &&
	       a.draw_written == b.draw_written &&
	       (!a.draw_written || (a.draw[0] == b.draw[0] && a.draw[1] == b.draw[1] && a.draw[2] == b.draw[2] && a.draw[3] == b.draw[3]));
}

static VkBuffer FakeBuf(uintptr_t v) { return reinterpret_cast<VkBuffer>(v); }

int main() {
	// SPIR-V sanity
	CHECK(kArgsGenSpirVCount >= 5 && kArgsGenSpirV[0] == 0x07230203u, "argsGen SPIR-V magic, count=%zu", (size_t)kArgsGenSpirVCount);

	// ---- deterministic edge cases ----
	const uint32_t flag_vals[] = {0, 1, 2, 3, 4, 0xffffffffu, 0xfffffffeu, 0x80000001u};
	const uint32_t cnt_vals[]  = {0, 1, 2, 3, 179, 180, 181, 0x80000000u, 0xffffffffu, 0xfffffffeu};
	for (uint32_t flags : flag_vals) {
		for (uint32_t c4 : cnt_vals) {
			for (uint32_t c5 : cnt_vals) {
				std::vector<uint32_t> ctr = {111, 222, 333, 444, c4, c5, 777, 888};
				for (int combo = 0; combo < 16; ++combo) {
					ArgsGenHostInputs in;
					in.counters = ctr.data(); in.counter_words = (uint32_t)ctr.size(); in.flags = flags;
					in.write_lo = (combo & 1) != 0;
					in.write_hi = (combo & 2) != 0;
					in.write_draw = (combo & 4) != 0;
					in.draw_apply_halving = (combo & 8) != 0;
					in.draw_count_word_index = 4;
					in.instances = 1; in.first_vertex = 0; in.first_instance = 0;
					ArgsGenHostOutputs ref, mod;
					bool rok = ArgsGenGuestReference(in, ref);
					bool mok = ArgsGenHostModel(in, mod);
					CHECK(rok == mok, "flags=%08x c4=%u c5=%u combo=%d ok mismatch ref=%d mod=%d", flags, c4, c5, combo, rok, mok);
					if (rok) CHECK(Same(ref, mod), "flags=%08x c4=%u c5=%u combo=%d outputs differ", flags, c4, c5, combo);
					// spot-check d812 halving rule directly
					if (rok && in.write_lo) {
						bool halve = ((flags & 1) && !(flags & 2));
						CHECK(mod.lo == (halve ? c4 >> 1 : c4), "halving flags=%08x c4=%u lo=%u", flags, c4, mod.lo);
						CHECK(!in.write_hi || mod.hi == c5, "hi copy");
						if (in.write_draw) CHECK(mod.draw[0] == (in.draw_apply_halving && halve ? c4 >> 1 : c4) && mod.draw[1] == 1 && mod.draw[2] == 0 && mod.draw[3] == 0, "draw pack c4");
					}
				}
				// draw count word = 5 and = 2 and = 7
				for (uint32_t idx : {5u, 2u, 7u, 0u}) {
					ArgsGenHostInputs in;
					in.counters = ctr.data(); in.counter_words = (uint32_t)ctr.size(); in.flags = flags;
					in.write_lo = false; in.write_hi = false; in.write_draw = true;
					in.draw_count_word_index = idx; in.instances = 9; in.first_vertex = 17; in.first_instance = 3;
					ArgsGenHostOutputs ref, mod;
					bool rok = ArgsGenGuestReference(in, ref);
					bool mok = ArgsGenHostModel(in, mod);
					CHECK(rok == mok && Same(ref, mod), "draw idx=%u flags=%08x", idx, flags);
					if (mok) CHECK(mod.draw[0] == ctr[idx] && mod.draw[1] == 9 && mod.draw[2] == 17 && mod.draw[3] == 3, "draw fields idx=%u", idx);
				}
			}
		}
	}

	// insufficient capacity: both must refuse
	{
		std::vector<uint32_t> ctr = {1, 2, 3, 4, 180}; // 5 words: no word5
		ArgsGenHostInputs in;
		in.counters = ctr.data(); in.counter_words = 5; in.flags = 1; in.write_lo = true; in.write_hi = true;
		ArgsGenHostOutputs o1, o2;
		CHECK(!ArgsGenGuestReference(in, o1), "refuse word5 missing (ref)");
		CHECK(!ArgsGenHostModel(in, o2), "refuse word5 missing (model)");
		in.write_hi = false; in.draw_count_word_index = 5; in.write_draw = true;
		CHECK(!ArgsGenGuestReference(in, o1) && !ArgsGenHostModel(in, o2), "refuse draw word5 missing");
		in.write_draw = false; in.write_lo = false; in.write_hi = false;
		CHECK(!ArgsGenGuestReference(in, o1) && !ArgsGenHostModel(in, o2), "refuse no writes (model); ref writes nothing");
	}

	// ---- randomized differential ----
	{
		std::mt19937 rng(0x1c55d7dc);
		uint32_t refused = 0;
		for (int iter = 0; iter < 200000; ++iter) {
			uint32_t nwords = rng() % 17;
			std::vector<uint32_t> ctr(nwords);
			for (auto& w : ctr) {
				switch (rng() % 4) { case 0: w = rng() % 8; break; case 1: w = rng() % 1000; break; case 2: w = 0xffffffffu - rng() % 4; break; default: w = rng(); }
			}
			ArgsGenHostInputs in;
			in.counters = ctr.empty() ? nullptr : ctr.data(); in.counter_words = nwords; in.flags = rng();
			in.write_lo = rng() & 1; in.write_hi = rng() & 1; in.write_draw = rng() & 1;
			in.draw_apply_halving = rng() & 1;
			in.draw_count_word_index = rng() % 10;
			in.instances = rng(); in.first_vertex = rng(); in.first_instance = rng();
			ArgsGenHostOutputs ref, mod;
			bool rok = ArgsGenGuestReference(in, ref);
			bool mok = ArgsGenHostModel(in, mod);
			if (rok != mok || (rok && !Same(ref, mod))) {
				std::printf("FAIL rand iter=%d nwords=%u flags=%08x lo=%d hi=%d drw=%d idx=%u rok=%d mok=%d\n", iter, nwords, in.flags, in.write_lo, in.write_hi, in.write_draw, in.draw_count_word_index, rok, mok);
				++g_fail;
				break;
			}
			if (!rok) ++refused;
			++g_pass;
		}
		std::printf("randomized: 200000 iters done, refused=%u\n", refused);
	}

	// ---- ValidateArgsGenDesc ----
	auto base_desc = [] {
		ArgsGenDesc d;
		d.counter_buffer = FakeBuf(0x1000); d.counter_offset_bytes = 0; d.counter_capacity_words = 6;
		d.flag_buffer = FakeBuf(0x2000); d.flag_offset_bytes = 0; d.flag_capacity_words = 1;
		d.dispatch_lo_buffer = FakeBuf(0x3000); d.dispatch_lo_offset_bytes = 0; d.dispatch_lo_capacity_words = 1;
		d.dispatch_hi_buffer = FakeBuf(0x4000); d.dispatch_hi_offset_bytes = 0; d.dispatch_hi_capacity_words = 1;
		d.draw_buffer = FakeBuf(0x5000); d.draw_offset_bytes = 0; d.draw_capacity_words = 4;
		d.write_lo = true; d.write_hi = true; d.write_draw = true;
		d.draw_count_word_index = 4; d.draw_instances = 1;
		return d;
	};
	{
		ArgsGenDesc d = base_desc();
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::None, "base desc valid (%d)", (int)ValidateArgsGenDesc(d));
		d.counter_capacity_words = 5;
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::CounterWordOutOfRange, "cap5 + hi needs word5");
		d.write_hi = false; d.draw_count_word_index = 5;
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::CounterWordOutOfRange, "cap5 + draw word5");
		d.draw_count_word_index = 4;
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::None, "cap5 ok without hi/draw5");
		d.counter_capacity_words = 4;
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::CounterWordOutOfRange, "cap4 rejects word4");
		d.counter_capacity_words = 6; d.counter_offset_bytes = 2;
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::MisalignedOffset, "misaligned counter offset");
		d.counter_offset_bytes = 0; d.draw_offset_bytes = 4;
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::MisalignedOffset, "draw offset not 16B aligned");
		d.draw_offset_bytes = 16; d.draw_capacity_words = 3;
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::DrawRecordOutOfRange, "draw cap 3");
		d.draw_capacity_words = 4; d.dispatch_lo_buffer = VK_NULL_HANDLE;
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::NullBuffer, "null lo buffer");
		d.dispatch_lo_buffer = FakeBuf(0x3000); d.write_lo = d.write_hi = d.write_draw = false;
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::InvalidArgument, "no writes enabled");
		d.write_lo = true; d.flag_capacity_words = 0;
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::FlagWordOutOfRange, "flag cap 0");
		// huge offset: byte offset whose word index exceeds u32 -> rejected (as misaligned bucket)
		d.flag_capacity_words = 1; d.counter_offset_bytes = (VkDeviceSize)0xffffffffull * 4ull + 16ull;
		CHECK(ValidateArgsGenDesc(d) != ArgsGenReject::None, "counter offset overflow rejected, got %d", (int)ValidateArgsGenDesc(d));
		// partial overlap: draw (4 words) over counter word4 in same buffer, not identical range
		d = base_desc();
		d.draw_buffer = d.counter_buffer; d.counter_offset_bytes = 0; d.draw_offset_bytes = 48; // words [12,16) vs ctr word4 abs4 disjoint -> valid
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::None, "draw disjoint same-buffer ok (%d)", (int)ValidateArgsGenDesc(d));
		d.draw_offset_bytes = 12; // not 16B aligned -> misaligned first
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::MisalignedOffset, "draw off 12 misaligned");
		d.draw_offset_bytes = 0; // draw words [0,4) vs counter word4 [4,5) disjoint, vs word5 [5,6) disjoint -> ok (draw write happens after reads)
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::None, "draw [0,4) vs ctr words 4,5 disjoint ok (%d)", (int)ValidateArgsGenDesc(d));
		d.draw_offset_bytes = 16; // draw [4,8) partially overlaps ctr word4 [4,5) and word5 -> partial
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::PartialOverlap, "draw [4,8) partial overlap (%d)", (int)ValidateArgsGenDesc(d));
		// identical range aliasing allowed (read-first): lo buffer == counter buffer at word4
		d = base_desc();
		d.dispatch_lo_buffer = d.counter_buffer; d.dispatch_lo_offset_bytes = 16; // word 4
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::None, "identical-range alias ok (%d)", (int)ValidateArgsGenDesc(d));
		d.dispatch_lo_offset_bytes = 20; // word5: lo writes word5 while hi reads word5 (identical to hi range, disjoint from lo-read word4) -- ranges: ctr4[4,5) lo[5,6) disjoint -> ok
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::None, "lo at word5 disjoint from read word4 (%d)", (int)ValidateArgsGenDesc(d));
		// zero counters are valid (capacity is what matters, not values)
		d = base_desc();
		CHECK(ValidateArgsGenDesc(d) == ArgsGenReject::None, "zero-value counters valid by capacity");
	}

	// ---- ValidateArgsGenDescEx: reject parity + evidence sanity --------
	// Legacy ValidateArgsGenDesc is a wrapper over the same core, so reject
	// parity must hold for every descriptor; the evidence fields (stage,
	// failing role, echoed capacities/offsets, required words, alignment
	// and offset-word screens) must stay consistent with the descriptor
	// and with the stage order documented in argsGen.h.
	{
		auto stage_reject_ok = [](const ArgsGenValidationEvidence& ev) {
			switch (ev.stage) {
				case ArgsGenValidationStage::None: return ev.reject == ArgsGenReject::None;
				case ArgsGenValidationStage::InvalidArgument: return ev.reject == ArgsGenReject::InvalidArgument;
				case ArgsGenValidationStage::Alignment: return ev.reject == ArgsGenReject::MisalignedOffset;
				case ArgsGenValidationStage::CounterBuffer: return ev.reject == ArgsGenReject::NullBuffer;
				case ArgsGenValidationStage::CounterCapacity:
					return ev.reject == ArgsGenReject::CounterWordOutOfRange;
				case ArgsGenValidationStage::CounterOffsetOverflow: return ev.reject == ArgsGenReject::OffsetOverflow;
				case ArgsGenValidationStage::FlagWord:
					return ev.reject == ArgsGenReject::NullBuffer || ev.reject == ArgsGenReject::FlagWordOutOfRange;
				case ArgsGenValidationStage::DispatchLo:
					return ev.reject == ArgsGenReject::NullBuffer || ev.reject == ArgsGenReject::DispatchLoOutOfRange;
				case ArgsGenValidationStage::DispatchHi:
					return ev.reject == ArgsGenReject::NullBuffer || ev.reject == ArgsGenReject::DispatchHiOutOfRange;
				case ArgsGenValidationStage::DrawRecord:
					return ev.reject == ArgsGenReject::NullBuffer || ev.reject == ArgsGenReject::DrawRecordOutOfRange;
				case ArgsGenValidationStage::PartialOverlap: return ev.reject == ArgsGenReject::PartialOverlap;
				case ArgsGenValidationStage::RecordPreconditions: return false; // validate-only path never sets it
			}
			return false;
		};
		auto words_valid = [](VkDeviceSize off) {
			return (off & 3u) == 0 && (off / sizeof(uint32_t)) <= 0xffffffffull;
		};
		std::mt19937                                       rng(0x5eed1234u);
		const VkBuffer                                     buf_pool[] = {VK_NULL_HANDLE, FakeBuf(0x1000), FakeBuf(0x2000), FakeBuf(0x3000)};
		const VkDeviceSize                                 off_pool[] = {0, 1, 2, 4, 6, 8, 12, 16, 20, 32, 48, 64,
		                                                                 (VkDeviceSize)0xfffffffcu * 4ull,
		                                                                 (VkDeviceSize)0xffffffffull * 4ull + 16ull,
		                                                                 (VkDeviceSize)0x40000000ull * 4ull};
		const uint32_t                                     cap_pool[] = {0, 1, 2, 3, 4, 5, 6, 7, 12, 100, 0xffffffffu};
		const uint32_t                                     idx_pool[] = {0, 1, 2, 4, 5, 6, 9, 0xffffffffu};
		uint32_t                                           seen_by_reject[11] = {};
		for (int iter = 0; iter < 20000; ++iter) {
			ArgsGenDesc d;
			d.counter_buffer = buf_pool[rng() % 4]; d.counter_offset_bytes = off_pool[rng() % 15];
			d.counter_capacity_words = cap_pool[rng() % 11];
			d.flag_buffer = buf_pool[rng() % 4]; d.flag_offset_bytes = off_pool[rng() % 15];
			d.flag_capacity_words = cap_pool[rng() % 11];
			d.dispatch_lo_buffer = buf_pool[rng() % 4]; d.dispatch_lo_offset_bytes = off_pool[rng() % 15];
			d.dispatch_lo_capacity_words = cap_pool[rng() % 11];
			d.dispatch_hi_buffer = buf_pool[rng() % 4]; d.dispatch_hi_offset_bytes = off_pool[rng() % 15];
			d.dispatch_hi_capacity_words = cap_pool[rng() % 11];
			d.draw_buffer = buf_pool[rng() % 4]; d.draw_offset_bytes = off_pool[rng() % 15];
			d.draw_capacity_words = cap_pool[rng() % 11];
			d.write_lo = (rng() & 1) != 0; d.write_hi = (rng() & 1) != 0; d.write_draw = (rng() & 1) != 0;
			d.draw_apply_halving = (rng() & 1) != 0;
			d.draw_count_word_index = idx_pool[rng() % 8];
			d.draw_instances = rng(); d.draw_first_vertex = rng(); d.draw_first_instance = rng();
			if (rng() % 16 == 0) d.write_lo = d.write_hi = d.write_draw = false;

			const ArgsGenValidationEvidence ev     = ValidateArgsGenDescEx(d);
			const ArgsGenReject             legacy = ValidateArgsGenDesc(d);
			if ((uint32_t)ev.reject < 11) ++seen_by_reject[(uint32_t)ev.reject];
			CHECK(ev.reject == legacy, "Ex parity iter=%d ex=%d legacy=%d", iter, (int)ev.reject, (int)legacy);
			CHECK(ev.ok() == (legacy == ArgsGenReject::None) && (bool)ev == ev.ok(), "Ex ok() iter=%d", iter);
			CHECK(stage_reject_ok(ev), "Ex stage/reject mapping iter=%d stage=%d reject=%d", iter, (int)ev.stage, (int)ev.reject);
			if (ev.reject == ArgsGenReject::None) {
				CHECK(ev.stage == ArgsGenValidationStage::None && ev.failing_role == ArgsGenRole::None,
				      "Ex success has no stage/role iter=%d", iter);
			} else {
				CHECK(ev.stage != ArgsGenValidationStage::None &&
				          (ev.reject != ArgsGenReject::InvalidArgument ? ev.failing_role != ArgsGenRole::None
				                                                       : ev.failing_role == ArgsGenRole::None),
				      "Ex failure sets stage/role iter=%d stage=%d role=%d", iter, (int)ev.stage, (int)ev.failing_role);
			}
			CHECK(ev.counter_capacity_words == d.counter_capacity_words && ev.flag_capacity_words == d.flag_capacity_words &&
			          ev.dispatch_lo_capacity_words == d.dispatch_lo_capacity_words &&
			          ev.dispatch_hi_capacity_words == d.dispatch_hi_capacity_words &&
			          ev.draw_capacity_words == d.draw_capacity_words,
			      "Ex capacities echoed iter=%d", iter);
			CHECK(ev.counter_offset_bytes == d.counter_offset_bytes && ev.flag_offset_bytes == d.flag_offset_bytes &&
			          ev.dispatch_lo_offset_bytes == d.dispatch_lo_offset_bytes &&
			          ev.dispatch_hi_offset_bytes == d.dispatch_hi_offset_bytes &&
			          ev.draw_offset_bytes == d.draw_offset_bytes,
			      "Ex offsets echoed iter=%d", iter);
			CHECK(ev.write_lo == d.write_lo && ev.write_hi == d.write_hi && ev.write_draw == d.write_draw &&
			          ev.draw_apply_halving == d.draw_apply_halving && ev.draw_count_word_index == d.draw_count_word_index,
			      "Ex enables/draw index echoed iter=%d", iter);
			const bool need_lo = d.write_lo || (d.write_draw && d.draw_count_word_index == kArgsGenCounterWordLo);
			const bool need_hi = d.write_hi || (d.write_draw && d.draw_count_word_index == kArgsGenCounterWordHi);
			const bool need_dr =
			    d.write_draw && d.draw_count_word_index != kArgsGenCounterWordLo && d.draw_count_word_index != kArgsGenCounterWordHi;
			CHECK(ev.need_counter_word_lo == need_lo && ev.need_counter_word_hi == need_hi &&
			          ev.need_counter_word_draw == need_dr,
			      "Ex need_* recomputed iter=%d", iter);
			uint32_t req_counter = 0;
			if (need_lo || need_hi || need_dr) {
				uint32_t mx = 0;
				if (need_lo) mx = kArgsGenCounterWordLo;
				if (need_hi && kArgsGenCounterWordHi > mx) mx = kArgsGenCounterWordHi;
				if (need_dr && d.draw_count_word_index > mx) mx = d.draw_count_word_index;
				req_counter = mx == 0xffffffffu ? 0xffffffffu : mx + 1u;
			}
			CHECK(ev.flag_required_words == 1 && ev.dispatch_lo_required_words == (d.write_lo ? 1u : 0u) &&
			          ev.dispatch_hi_required_words == (d.write_hi ? 1u : 0u) &&
			          ev.draw_required_words == (d.write_draw ? 4u : 0u) && ev.counter_required_words == req_counter,
			      "Ex required words recomputed iter=%d req_counter=%u got=%u", iter, req_counter, ev.counter_required_words);
			CHECK(ev.counter_offset_aligned == ((d.counter_offset_bytes & 3u) == 0) &&
			          ev.flag_offset_aligned == ((d.flag_offset_bytes & 3u) == 0) &&
			          ev.dispatch_lo_offset_aligned == ((d.dispatch_lo_offset_bytes & 3u) == 0) &&
			          ev.dispatch_hi_offset_aligned == ((d.dispatch_hi_offset_bytes & 3u) == 0) &&
			          ev.draw_offset_aligned == ((d.draw_offset_bytes & 3u) == 0) &&
			          ev.draw_offset_16byte_aligned == ((d.draw_offset_bytes & 15u) == 0),
			      "Ex alignment bits recomputed iter=%d", iter);
			const bool cv = words_valid(d.counter_offset_bytes), fv = words_valid(d.flag_offset_bytes);
			const bool lv = words_valid(d.dispatch_lo_offset_bytes), hv = words_valid(d.dispatch_hi_offset_bytes);
			const bool dv = words_valid(d.draw_offset_bytes);
			CHECK(ev.counter_offset_words_valid == cv && ev.flag_offset_words_valid == fv &&
			          ev.dispatch_lo_offset_words_valid == lv && ev.dispatch_hi_offset_words_valid == hv &&
			          ev.draw_offset_words_valid == dv,
			      "Ex offset-words-valid recomputed iter=%d", iter);
			CHECK((!cv || ev.counter_offset_words == d.counter_offset_bytes / 4u) &&
			          (!cv || ev.counter_offset_words_valid) && (cv || ev.counter_offset_words == 0) &&
			          (!fv || ev.flag_offset_words == d.flag_offset_bytes / 4u) && (fv || ev.flag_offset_words == 0) &&
			          (!lv || ev.dispatch_lo_offset_words == d.dispatch_lo_offset_bytes / 4u) &&
			          (!hv || ev.dispatch_hi_offset_words == d.dispatch_hi_offset_bytes / 4u) &&
			          (!dv || ev.draw_offset_words == d.draw_offset_bytes / 4u),
			      "Ex offset words values iter=%d", iter);
			if (ev.stage == ArgsGenValidationStage::PartialOverlap) {
				CHECK(ev.overlap_role_a != ArgsGenRole::None && ev.overlap_role_b != ArgsGenRole::None &&
				          ev.overlap_a_begin_words < ev.overlap_a_end_words &&
				          ev.overlap_b_begin_words < ev.overlap_b_end_words &&
				          ev.overlap_a_begin_words < ev.overlap_b_end_words &&
				          ev.overlap_b_begin_words < ev.overlap_a_end_words &&
				          ev.failing_role == ev.overlap_role_b,
				      "Ex overlap detail iter=%d a=%d b=%d", iter, (int)ev.overlap_role_a, (int)ev.overlap_role_b);
			} else {
				CHECK(ev.overlap_role_a == ArgsGenRole::None && ev.overlap_role_b == ArgsGenRole::None &&
				          ev.overlap_a_begin_words == 0 && ev.overlap_a_end_words == 0 &&
				          ev.overlap_b_begin_words == 0 && ev.overlap_b_end_words == 0,
				      "Ex no overlap detail outside PartialOverlap iter=%d", iter);
			}
			// Both zero before the capacity screens pass; once populated,
			// checked == max == counter_offset + true highest accessed
			// index (see the directed pin below).
			CHECK(ev.counter_max_access_index_words == ev.counter_checked_access_index_words,
			      "Ex max==checked access index iter=%d checked=%llu max=%llu", iter,
			      (unsigned long long)ev.counter_checked_access_index_words,
			      (unsigned long long)ev.counter_max_access_index_words);
		}
		std::printf("ValidateArgsGenDescEx random: seen_by_reject:");
		for (int i = 0; i < 11; ++i) std::printf(" %d:%u", i, seen_by_reject[i]);
		std::printf("\n");
	}

	// Directed ValidateArgsGenDescEx evidence (stage/role pairs).
	{
		ArgsGenDesc d = base_desc();
		ArgsGenValidationEvidence ev = ValidateArgsGenDescEx(d);
		CHECK(ev.ok() && ev.stage == ArgsGenValidationStage::None && ev.failing_role == ArgsGenRole::None,
		      "Ex directed base valid");
		CHECK(ev.counter_capacity_words == 6 && ev.flag_capacity_words == 1 && ev.dispatch_lo_capacity_words == 1 &&
		          ev.dispatch_hi_capacity_words == 1 && ev.draw_capacity_words == 4,
		      "Ex directed capacities echoed");
		CHECK(ev.counter_required_words == 6 && ev.flag_required_words == 1 && ev.dispatch_lo_required_words == 1 &&
		          ev.dispatch_hi_required_words == 1 && ev.draw_required_words == 4,
		      "Ex directed required words (max accessed word 5 -> 6)");
		CHECK(ev.need_counter_word_lo && ev.need_counter_word_hi && !ev.need_counter_word_draw,
		      "Ex directed need flags (draw index 4 aliases lo)");
		CHECK(ev.counter_checked_access_index_words == 5 && ev.counter_max_access_index_words == 5,
		      "Ex directed checked==max==5 at offset 0");

		d = base_desc(); d.flag_offset_bytes = 2;
		ev = ValidateArgsGenDescEx(d);
		CHECK(ev.reject == ArgsGenReject::MisalignedOffset && ev.stage == ArgsGenValidationStage::Alignment &&
		          ev.failing_role == ArgsGenRole::FlagWord && !ev.flag_offset_aligned && !ev.flag_offset_words_valid &&
		          ev.counter_capacity_words == 6 && ev.flag_capacity_words == 1,
		      "Ex directed misaligned flag: stage/role, other fields still echoed");

		d = base_desc(); d.counter_capacity_words = 5;
		ev = ValidateArgsGenDescEx(d);
		CHECK(ev.reject == ArgsGenReject::CounterWordOutOfRange && ev.stage == ArgsGenValidationStage::CounterCapacity &&
		          ev.failing_role == ArgsGenRole::CounterWordHi && ev.counter_required_words == 6 &&
		          ev.counter_capacity_words == 5,
		      "Ex directed counter cap5: hi word role");

		d = base_desc(); d.draw_count_word_index = 7;
		ev = ValidateArgsGenDescEx(d);
		CHECK(ev.reject == ArgsGenReject::CounterWordOutOfRange && ev.stage == ArgsGenValidationStage::CounterCapacity &&
		          ev.failing_role == ArgsGenRole::CounterWordDraw && ev.counter_required_words == 8 &&
		          ev.need_counter_word_draw,
		      "Ex directed draw word 7 out of range");

		d = base_desc(); d.flag_capacity_words = 0;
		ev = ValidateArgsGenDescEx(d);
		CHECK(ev.reject == ArgsGenReject::FlagWordOutOfRange && ev.stage == ArgsGenValidationStage::FlagWord &&
		          ev.failing_role == ArgsGenRole::FlagWord,
		      "Ex directed flag cap 0");

		d = base_desc(); d.write_lo = d.write_hi = d.write_draw = false;
		ev = ValidateArgsGenDescEx(d);
		CHECK(ev.reject == ArgsGenReject::InvalidArgument && ev.stage == ArgsGenValidationStage::InvalidArgument &&
		          ev.failing_role == ArgsGenRole::None,
		      "Ex directed no-writes: InvalidArgument stage, no role");

		d = base_desc(); d.draw_buffer = d.counter_buffer; d.draw_offset_bytes = 16; // draw words [4,8)
		ev = ValidateArgsGenDescEx(d);
		CHECK(ev.reject == ArgsGenReject::PartialOverlap && ev.stage == ArgsGenValidationStage::PartialOverlap &&
		          ev.overlap_role_a == ArgsGenRole::CounterWordLo && ev.overlap_role_b == ArgsGenRole::DrawRecord &&
		          ev.overlap_a_begin_words == 4 && ev.overlap_a_end_words == 5 && ev.overlap_b_begin_words == 4 &&
		          ev.overlap_b_end_words == 8 && ev.failing_role == ArgsGenRole::DrawRecord,
		      "Ex directed partial overlap detail (ctrLo[4,5) vs draw[4,8))");
	}

	// FIXED OVERFLOW-SCREEN PIN: the u32 offset-overflow screen checks
	// counter_offset + the TRUE highest accessed index (checked == max).
	// With lo+hi+draw(idx2) enabled the true max accessed index is 5,
	// so counter_offset_words = 0xfffffffc (hi sum 0x1_0000_0001) now
	// rejects OffsetOverflow; the draw index 2 no longer masks it.
	{
		ArgsGenDesc d = base_desc();
		d.write_lo = d.write_hi = d.write_draw = true;
		d.draw_count_word_index = 2;
		d.counter_offset_bytes = (VkDeviceSize)0xfffffffcu * 4ull;
		d.counter_capacity_words = 6;
		const ArgsGenValidationEvidence ev = ValidateArgsGenDescEx(d);
		CHECK(ev.counter_checked_access_index_words == 0xfffffffcu + 5ull &&
		          ev.counter_max_access_index_words == 0xfffffffcu + 5ull &&
		          ev.counter_checked_access_index_words > 0xffffffffull &&
		          ev.counter_max_access_index_words > 0xffffffffull,
		      "Ex fixed pin: checked==max(idx5) overflows u32 (checked=%llu max=%llu)",
		      (unsigned long long)ev.counter_checked_access_index_words,
		      (unsigned long long)ev.counter_max_access_index_words);
		CHECK(ev.reject == ArgsGenReject::OffsetOverflow &&
		          ev.stage == ArgsGenValidationStage::CounterOffsetOverflow &&
		          ev.failing_role == ArgsGenRole::CounterBuffer &&
		          ValidateArgsGenDesc(d) == ArgsGenReject::OffsetOverflow,
		      "Ex fixed pin: true-max overflow rejects OffsetOverflow (draw idx2 no longer masks hi)");
		// Companion: when the checked/max index itself (draw idx 9)
		// overflows, the screen likewise fires.
		d.draw_count_word_index = 9; d.counter_capacity_words = 16;
		const ArgsGenValidationEvidence ev2 = ValidateArgsGenDescEx(d);
		CHECK(ev2.reject == ArgsGenReject::OffsetOverflow &&
		          ev2.stage == ArgsGenValidationStage::CounterOffsetOverflow &&
		          ev2.failing_role == ArgsGenRole::CounterBuffer &&
		          ev2.counter_checked_access_index_words == 0xfffffffcu + 9ull &&
		          ev2.counter_max_access_index_words == 0xfffffffcu + 9ull &&
		          ValidateArgsGenDesc(d) == ArgsGenReject::OffsetOverflow,
		      "Ex fixed pin companion: checked==max draw idx 9 overflow rejects");
	}

	// ---- RecordArgsGenEx: refusal evidence (no recording attempted) -----
	{
		const VulkanDispatch dispatch{}; // all null: incomplete if reached
		ArgsGenPipeline pipe{};
		pipe.set_layout = reinterpret_cast<VkDescriptorSetLayout>(uintptr_t{0x1111});
		pipe.layout = reinterpret_cast<VkPipelineLayout>(uintptr_t{0x2222});
		pipe.pipeline = reinterpret_cast<VkPipeline>(uintptr_t{0x3333});
		const VkCommandBuffer cmd = reinterpret_cast<VkCommandBuffer>(uintptr_t{0x4444});
		const VkDescriptorSet   set = reinterpret_cast<VkDescriptorSet>(uintptr_t{0x5555});
		ArgsGenReject           rej = ArgsGenReject::None;
		ArgsGenValidationEvidence ev{};
		// Null cmd / null set / invalid pipeline: RecordPreconditions
		// override, descriptor capacities still echoed from ValidateEx.
		for (int which = 0; which < 3; ++which) {
			ArgsGenDesc d = base_desc();
			ArgsGenPipeline p = pipe;
			VkCommandBuffer c = cmd;
			VkDescriptorSet   s = set;
			if (which == 0) c = VK_NULL_HANDLE;
			if (which == 1) s = VK_NULL_HANDLE;
			if (which == 2) p = ArgsGenPipeline{};
			rej = ArgsGenReject::None; ev = {};
			CHECK(!RecordArgsGenEx(c, dispatch, p, s, d, &rej, &ev) && rej == ArgsGenReject::InvalidArgument &&
			          ev.reject == ArgsGenReject::InvalidArgument &&
			          ev.stage == ArgsGenValidationStage::RecordPreconditions && ev.failing_role == ArgsGenRole::None &&
			          ev.counter_capacity_words == d.counter_capacity_words && ev.draw_capacity_words == d.draw_capacity_words,
			      "RecordEx precondition refusal #%d: stage override, desc fields preserved", which);
		}
		// Valid desc + valid handles, incomplete dispatch table.
		{
			ArgsGenDesc d = base_desc();
			rej = ArgsGenReject::None; ev = {};
			CHECK(!RecordArgsGenEx(cmd, dispatch, pipe, set, d, &rej, &ev) && rej == ArgsGenReject::InvalidArgument &&
			          ev.stage == ArgsGenValidationStage::RecordPreconditions,
			      "RecordEx incomplete dispatch: RecordPreconditions");
		}
		// Invalid desc with valid handles: validation stage NOT overridden
		// (validation is checked before dispatch completeness).
		{
			ArgsGenDesc d = base_desc(); d.flag_capacity_words = 0;
			rej = ArgsGenReject::None; ev = {};
			CHECK(!RecordArgsGenEx(cmd, dispatch, pipe, set, d, &rej, &ev) && rej == ArgsGenReject::FlagWordOutOfRange &&
			          ev.reject == ArgsGenReject::FlagWordOutOfRange && ev.stage == ArgsGenValidationStage::FlagWord &&
			          ev.failing_role == ArgsGenRole::FlagWord,
			      "RecordEx invalid desc: validation stage preserved");
			// Null cmd beats an invalid desc (preconditions checked first),
			// but the descriptor capacities are still populated.
			rej = ArgsGenReject::None; ev = {};
			CHECK(!RecordArgsGenEx(VK_NULL_HANDLE, dispatch, pipe, set, d, &rej, &ev) &&
			          rej == ArgsGenReject::InvalidArgument && ev.stage == ArgsGenValidationStage::RecordPreconditions &&
			          ev.flag_capacity_words == 0 && ev.counter_capacity_words == d.counter_capacity_words,
			      "RecordEx null cmd + invalid desc: preconditions win, desc echoed");
		}
		// Null out-params must not crash; legacy wrapper agrees on refusal.
		{
			ArgsGenDesc d = base_desc();
			CHECK(!RecordArgsGenEx(VK_NULL_HANDLE, dispatch, pipe, set, d, nullptr, nullptr) &&
			          !RecordArgsGen(VK_NULL_HANDLE, dispatch, pipe, set, d, nullptr),
			      "RecordEx/Record null outs refused without crash");
		}
	}

	// ---- ArgsGenGuestReferenceEx: all-or-nothing vs legacy partial fill -
	{
		auto is_empty = [](const ArgsGenHostOutputs& o) {
			return !o.lo_written && o.lo == 0 && !o.hi_written && o.hi == 0 && !o.draw_written && o.draw[0] == 0 &&
			       o.draw[1] == 0 && o.draw[2] == 0 && o.draw[3] == 0;
		};
		// Hi word missing: legacy fills lo then refuses; Ex refuses empty
		// (but stages the in-range lo value in its evidence).
		{
			std::vector<uint32_t> ctr = {10, 20, 30, 40, 0xfffffffeu}; // words 0..4
			ArgsGenHostInputs in;
			in.counters = ctr.data(); in.counter_words = 5; in.flags = 1;
			in.write_lo = true; in.write_hi = true;
			ArgsGenHostOutputs legacy_out, model_out;
			CHECK(!ArgsGenGuestReference(in, legacy_out) && legacy_out.lo_written && legacy_out.lo == 0x7fffffffu &&
			          !legacy_out.hi_written,
			      "GuestRefEx legacy: partial lo fill on hi refusal (documented)");
			CHECK(!ArgsGenHostModel(in, model_out) && is_empty(model_out),
			      "GuestRefEx legacy: HostModel refuses empty (reads before writes)");
			const ArgsGenHostEvidence ev = ArgsGenGuestReferenceEx(in);
			CHECK(!ev.ok() && ev.reject == ArgsGenReject::CounterWordOutOfRange &&
			          ev.failing_role == ArgsGenRole::CounterWordHi && is_empty(ev.outputs) &&
			          ev.counter_lo_in_range && ev.counter_lo_value == 0xfffffffeu && !ev.counter_hi_in_range &&
			          ev.halve_condition == 1 && ev.integer_value_screen_passed && ev.index_overflow_screen_passed,
			      "GuestRefEx hi missing: all-or-nothing, lo staged, role=hi");
		}
		// Draw word out of range after lo: same partial-vs-empty contrast.
		{
			std::vector<uint32_t> ctr = {1, 2, 3, 4, 100, 200};
			ArgsGenHostInputs in;
			in.counters = ctr.data(); in.counter_words = 6; in.flags = 0;
			in.write_lo = true; in.write_draw = true; in.draw_count_word_index = 7;
			in.instances = 9; in.first_vertex = 17; in.first_instance = 3;
			ArgsGenHostOutputs legacy_out;
			CHECK(!ArgsGenGuestReference(in, legacy_out) && legacy_out.lo_written && legacy_out.lo == 100 &&
			          !legacy_out.draw_written,
			      "GuestRefEx legacy: partial lo fill on draw refusal");
			const ArgsGenHostEvidence ev = ArgsGenGuestReferenceEx(in);
			CHECK(!ev.ok() && ev.reject == ArgsGenReject::CounterWordOutOfRange &&
			          ev.failing_role == ArgsGenRole::CounterWordDraw && is_empty(ev.outputs) &&
			          ev.counter_lo_in_range && ev.counter_lo_value == 100 && !ev.counter_draw_in_range &&
			          ev.need_counter_word_draw,
			      "GuestRefEx draw missing: all-or-nothing, role=draw");
		}
		// No writes / null counters.
		{
			std::vector<uint32_t> ctr = {1, 2, 3, 4, 5, 6};
			ArgsGenHostInputs in;
			in.counters = ctr.data(); in.counter_words = 6; in.flags = 1;
			in.write_lo = in.write_hi = in.write_draw = false;
			ArgsGenHostEvidence ev = ArgsGenGuestReferenceEx(in);
			CHECK(!ev.ok() && ev.reject == ArgsGenReject::InvalidArgument && ev.failing_role == ArgsGenRole::None &&
			          is_empty(ev.outputs) && ev.integer_value_screen_passed,
			      "GuestRefEx no writes: InvalidArgument, empty");
			in.write_lo = true; in.counters = nullptr;
			ev = ArgsGenGuestReferenceEx(in);
			CHECK(!ev.ok() && ev.reject == ArgsGenReject::NullBuffer && ev.failing_role == ArgsGenRole::CounterWordLo &&
			          !ev.counters_present && !ev.counter_lo_in_range && is_empty(ev.outputs),
			      "GuestRefEx null counters (lo): NullBuffer role=lo");
			in.write_lo = false; in.write_hi = true; in.write_draw = true; in.draw_count_word_index = 2;
			ev = ArgsGenGuestReferenceEx(in);
			CHECK(!ev.ok() && ev.reject == ArgsGenReject::NullBuffer && ev.failing_role == ArgsGenRole::CounterWordHi,
			      "GuestRefEx null counters (hi+draw2): role=hi wins");
			in.write_hi = false;
			ev = ArgsGenGuestReferenceEx(in);
			CHECK(!ev.ok() && ev.reject == ArgsGenReject::NullBuffer && ev.failing_role == ArgsGenRole::CounterWordDraw,
			      "GuestRefEx null counters (draw2 only): role=draw");
		}
		// Draw index 4 aliases the lo word in the staged evidence.
		{
			std::vector<uint32_t> ctr = {1, 2, 3, 4, 0xfffffffeu, 6};
			ArgsGenHostInputs in;
			in.counters = ctr.data(); in.counter_words = 6; in.flags = 1;
			in.write_lo = false; in.write_draw = true; in.draw_count_word_index = 4;
			in.draw_apply_halving = true; in.instances = 9; in.first_vertex = 17; in.first_instance = 3;
			const ArgsGenHostEvidence ev = ArgsGenGuestReferenceEx(in);
			CHECK(ev.ok() && ev.reject == ArgsGenReject::None && ev.failing_role == ArgsGenRole::None &&
			          ev.need_counter_word_lo && !ev.need_counter_word_draw && ev.counter_draw_in_range &&
			          ev.counter_draw_value == 0xfffffffeu && ev.counter_lo_value == 0xfffffffeu &&
			          ev.outputs.draw_written && ev.outputs.draw[0] == 0x7fffffffu && ev.outputs.draw[1] == 9 &&
			          ev.outputs.draw[2] == 17 && ev.outputs.draw[3] == 3 && !ev.outputs.lo_written,
			      "GuestRefEx draw idx4 aliases lo value, halved");
		}
		// Extreme u32 values are in-domain (no value screen rejection).
		{
			std::vector<uint32_t> ctr = {0, 0xffffffffu, 1, 2, 0xffffffffu, 0xffffffffu};
			ArgsGenHostInputs in;
			in.counters = ctr.data(); in.counter_words = 6; in.flags = 0xffffffffu; // bit1 set -> no halve
			in.write_lo = true; in.write_hi = true;
			const ArgsGenHostEvidence ev = ArgsGenGuestReferenceEx(in);
			CHECK(ev.ok() && ev.halve_condition == 0 && ev.outputs.lo == 0xffffffffu && ev.outputs.hi == 0xffffffffu &&
			          ev.integer_value_screen_passed && ev.index_overflow_screen_passed,
			      "GuestRefEx UINT32_MAX values pass through unclamped");
		}
		// Seeded random parity: Ex ok <=> legacy ok <=> model ok; outputs
		// empty exactly on refusal; staged-value flags recomputed.
		{
			std::mt19937 rng(0xabcdef01u);
			for (int iter = 0; iter < 20000; ++iter) {
				uint32_t nwords = rng() % 10;
				std::vector<uint32_t> ctr(nwords);
				for (auto& w : ctr) w = (rng() % 4 == 0) ? 0xffffffffu - rng() % 4 : rng();
				ArgsGenHostInputs in;
				in.counters = ctr.empty() ? nullptr : ctr.data(); in.counter_words = nwords;
				if (!ctr.empty() && rng() % 8 == 0) in.counters = nullptr; // occasional null window
				in.flags = rng();
				in.write_lo = rng() & 1; in.write_hi = rng() & 1; in.write_draw = rng() & 1;
				in.draw_apply_halving = rng() & 1;
				in.draw_count_word_index = rng() % 10;
				in.instances = rng(); in.first_vertex = rng(); in.first_instance = rng();
				ArgsGenHostOutputs ref, mod;
				const bool rok = ArgsGenGuestReference(in, ref);
				const bool mok = ArgsGenHostModel(in, mod);
				const ArgsGenHostEvidence ev = ArgsGenGuestReferenceEx(in);
				CHECK(ev.ok() == rok && ev.ok() == mok && ev.counter_words == nwords &&
				          ev.counters_present == (in.counters != nullptr) && ev.flags == in.flags &&
				          ev.halve_condition == ArgsGenHalveCondition(in.flags) &&
				          ev.integer_value_screen_passed && ev.index_overflow_screen_passed,
				      "GuestRefEx random parity iter=%d ex=%d ref=%d mod=%d", iter, (int)ev.ok(), (int)rok, (int)mok);
				if (ev.ok()) {
					CHECK(Same(ev.outputs, ref) && Same(ev.outputs, mod), "GuestRefEx random outputs iter=%d", iter);
				} else {
					CHECK(is_empty(ev.outputs), "GuestRefEx random refusal empties outputs iter=%d", iter);
				}
				const bool want_lo = in.counters != nullptr && ev.need_counter_word_lo && nwords > kArgsGenCounterWordLo;
				const bool want_hi = in.counters != nullptr && ev.need_counter_word_hi && nwords > kArgsGenCounterWordHi;
				const bool want_dr = in.counters != nullptr && in.write_draw && in.draw_count_word_index < nwords;
				CHECK(ev.counter_lo_in_range == want_lo && ev.counter_hi_in_range == want_hi &&
				          ev.counter_draw_in_range == want_dr &&
				          (!want_lo || ev.counter_lo_value == ctr[kArgsGenCounterWordLo]) &&
				          (!want_hi || ev.counter_hi_value == ctr[kArgsGenCounterWordHi]) &&
				          (!want_dr || ev.counter_draw_value == ctr[in.draw_count_word_index]),
				      "GuestRefEx random staged flags/values iter=%d", iter);
			}
		}
	}

	// ---- CheckArgsGenHostDifferential: agreement + refusal normalization -
	// NOTE: mismatch_mask cannot be triggered through the public API.
	// CheckArgsGenHostDifferential constructs BOTH sides internally from
	// the same ArgsGenHostInputs (guest = ArgsGenGuestReferenceEx, host =
	// ArgsGenHostModel); ArgsGenHostInputs has no divergent-output knob,
	// override, or callback, and both formulations read the same words
	// with the same halving rule -- so for every public input they agree
	// (the 200k-iteration legacy differential above shows the same for
	// the bool pair). The mask/normalization logic is therefore pinned
	// via the refusal-normalization path: a refused side's outputs are
	// normalized to empty before comparing, so the legacy bool API's
	// partial fill can never masquerade as (dis)agreement.
	{
		auto is_empty = [](const ArgsGenHostOutputs& o) {
			return !o.lo_written && o.lo == 0 && !o.hi_written && o.hi == 0 && !o.draw_written && o.draw[0] == 0 &&
			       o.draw[1] == 0 && o.draw[2] == 0 && o.draw[3] == 0;
		};
		CHECK(kArgsGenDiffMismatchLo == 1u && kArgsGenDiffMismatchHi == 2u &&
		          kArgsGenDiffMismatchDrawCount == 4u && kArgsGenDiffMismatchDrawRest == 8u,
		      "HostDifferential mismatch bits are the documented single bits");
		// Success agreement.
		{
			std::vector<uint32_t> ctr = {1, 2, 3, 4, 0xfffffffeu, 77};
			ArgsGenHostInputs in;
			in.counters = ctr.data(); in.counter_words = 6; in.flags = 1;
			in.write_lo = in.write_hi = in.write_draw = true; in.draw_count_word_index = 5;
			in.draw_apply_halving = true; in.instances = 9; in.first_vertex = 17; in.first_instance = 3;
			const auto d = CheckArgsGenHostDifferential(in);
			CHECK(d.ok() && d.guest_ok && d.host_model_ok && d.outputs_match && d.mismatch_mask == 0 &&
			          Same(d.guest.outputs, d.host_model_outputs) && d.guest.outputs.lo == 0x7fffffffu &&
			          d.guest.outputs.hi == 77 && d.guest.outputs.draw[0] == 38,
			      "HostDifferential success: agree, mask 0, halved lo / copied hi+draw");
		}
		// Both-refuse normalization: legacy GuestReference partially fills
		// lo on this input, yet the differential reports clean agreement
		// with both sides normalized to empty outputs.
		{
			std::vector<uint32_t> ctr = {10, 20, 30, 40, 12345}; // 5 words: no hi word
			ArgsGenHostInputs in;
			in.counters = ctr.data(); in.counter_words = 5; in.flags = 1;
			in.write_lo = true; in.write_hi = true;
			ArgsGenHostOutputs legacy_out;
			CHECK(!ArgsGenGuestReference(in, legacy_out) && legacy_out.lo_written,
			      "HostDifferential premise: legacy bool API partially fills lo");
			const auto d = CheckArgsGenHostDifferential(in);
			CHECK(d.ok() && !d.guest_ok && !d.host_model_ok && d.outputs_match && d.mismatch_mask == 0 &&
			          is_empty(d.guest.outputs) && is_empty(d.host_model_outputs),
			      "HostDifferential both-refuse: ok() agreement, normalized empty, mask 0");
		}
		// Both-refuse variants: no writes, null counters, draw out of range.
		{
			std::vector<uint32_t> ctr = {1, 2, 3, 4, 5, 6};
			ArgsGenHostInputs in;
			in.counters = ctr.data(); in.counter_words = 6; in.flags = 0;
			in.write_lo = in.write_hi = in.write_draw = false;
			auto d = CheckArgsGenHostDifferential(in);
			CHECK(d.ok() && !d.guest_ok && !d.host_model_ok && d.mismatch_mask == 0 && is_empty(d.host_model_outputs),
			      "HostDifferential both-refuse: no writes");
			in.write_draw = true; in.counters = nullptr; in.draw_count_word_index = 2;
			d = CheckArgsGenHostDifferential(in);
			CHECK(d.ok() && !d.guest_ok && !d.host_model_ok && d.mismatch_mask == 0 && is_empty(d.guest.outputs),
			      "HostDifferential both-refuse: null counters");
			in.counters = ctr.data(); in.draw_count_word_index = 9;
			d = CheckArgsGenHostDifferential(in);
			CHECK(d.ok() && !d.guest_ok && !d.host_model_ok && d.mismatch_mask == 0,
			      "HostDifferential both-refuse: draw word out of range");
		}
		// Seeded random: agreement and mask==0 for every public input;
		// guest_ok tracks ArgsGenGuestReferenceEx, refused sides empty.
		{
			std::mt19937 rng(0x10203040u);
			for (int iter = 0; iter < 20000; ++iter) {
				uint32_t nwords = rng() % 10;
				std::vector<uint32_t> ctr(nwords);
				for (auto& w : ctr) w = rng();
				ArgsGenHostInputs in;
				in.counters = ctr.empty() ? nullptr : ctr.data(); in.counter_words = nwords;
				if (!ctr.empty() && rng() % 8 == 0) in.counters = nullptr;
				in.flags = rng();
				in.write_lo = rng() & 1; in.write_hi = rng() & 1; in.write_draw = rng() & 1;
				in.draw_apply_halving = rng() & 1;
				in.draw_count_word_index = rng() % 10;
				in.instances = rng(); in.first_vertex = rng(); in.first_instance = rng();
				const auto d = CheckArgsGenHostDifferential(in);
				const bool ex_ok = ArgsGenGuestReferenceEx(in).ok();
				CHECK(d.ok() && d.mismatch_mask == 0 && d.guest_ok == ex_ok && d.host_model_ok == ex_ok &&
				          (d.guest_ok || (is_empty(d.guest.outputs) && is_empty(d.host_model_outputs))) &&
				          (!d.guest_ok || Same(d.guest.outputs, d.host_model_outputs)),
				      "HostDifferential random agreement iter=%d guest=%d ex=%d mask=%u", iter, (int)d.guest_ok,
				      (int)ex_ok, d.mismatch_mask);
			}
		}
	}

	std::printf("argsGenHostTest: PASS=%d FAIL=%d -> %s\n", g_pass, g_fail, g_fail == 0 ? "PASS" : "FAIL");
	return g_fail == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_ARGS_GEN_TEST_MAIN
