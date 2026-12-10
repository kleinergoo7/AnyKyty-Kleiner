// Host-only regression test for the native_backend_visibility native module (GPU-free, no
// Vulkan device; fake VkBuffer handles / dispatch as in the original
// offline differential test this file was ported from in-tree).
// Guarded by NATIVE_BACKEND_VISIBILITY_TEST_MAIN: core/kyty/CMakeLists.txt globs graphics/**/*.cpp
// into kyty_gpu, so without the guard this TU would add a main() there.
// The standalone tests/CMakeLists.txt defines the macro for this target.

#ifdef NATIVE_BACKEND_VISIBILITY_TEST_MAIN

#include "graphics/native_backend/visibility.h"
#include "graphics/native_backend/backend/visibilityShaders.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>
using namespace Libs::Graphics::NativeBackend;
static int g_pass = 0, g_fail = 0;
#define CHECK(cond, ...) do { if (cond) { ++g_pass; } else { ++g_fail; std::printf("FAIL %d: ", __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)
static VkBuffer FakeBuf(uintptr_t v) { return reinterpret_cast<VkBuffer>(v); }
static uint32_t PoolVal(std::mt19937& rng) {
	std::uniform_int_distribution<int> d(0, 17);
	switch (d(rng)) {
		case 0: return 0x00000000u;
		case 1: return 0x80000000u;
		case 2: return 0x7f800000u;
		case 3: return 0xff800000u;
		case 4: return 0x7f7fffffu;
		case 5: return 0xff7fffffu;
		case 6: return 0x00000001u;
		case 7: return 0x80000001u;
		case 8: return 0x007fffffu;
		case 9: return 0x00800000u;
		default: {
			if (rng() % 2) { std::uniform_real_distribution<float> f(-1e30f, 1e30f); float x = f(rng); uint32_t v; std::memcpy(&v, &x, 4); return v; }
			uint32_t sign = (rng() % 2) ? 0x80000000u : 0u; uint32_t exp = rng() % 255; uint32_t mant = rng() & 0x7fffffu;
			return sign | (exp << 23) | mant;
		}
	}
}
struct Out { std::vector<uint32_t> recs; uint32_t count = 0xdeadbeefu; uint32_t merged[6] = {9,9,9,9,9,9}; };
static bool RunCase(const std::vector<uint32_t>& cand, const std::vector<uint32_t>& live, uint32_t cap, Out& a, Out& b, bool& ok_out) {
	a.recs.assign((size_t)std::max<uint32_t>(cap, 1) * 6, 0xaaaaaaaau); b = a;
	VisibilityHostInput in; in.candidates = cand.data(); in.live_words = live.data(); in.candidate_count = (uint32_t)live.size(); in.out_records = a.recs.data(); in.output_capacity_records = cap; in.header_count = &a.count; in.merged_out = a.merged;
	bool ra = VisibilityGuestReference(in);
	VisibilityHostInput in2 = in; in2.out_records = b.recs.data(); in2.header_count = &b.count; in2.merged_out = b.merged;
	bool rb = VisibilityNativeHostModel(in2);
	ok_out = ra;
	return ra == rb && (!ra || (a.count == b.count && std::memcmp(a.merged, b.merged, 24) == 0 && std::memcmp(a.recs.data(), b.recs.data(), (size_t)a.count * 24) == 0));
}
int main() {
	CHECK(kVisibilitySpirVCount >= 5 && kVisibilitySpirV[0] == 0x07230203u, "spirv magic %zu", (size_t)kVisibilitySpirVCount);
	std::mt19937 rng(0xfb3c1234u);
	// deterministic edges: empty, all-dead, all-live, chunk boundaries
	for (uint32_t n : {0u, 1u, 2u, 63u, 64u, 65u, 127u, 128u, 129u, 1000u}) {
		for (int mode = 0; mode < 3; ++mode) {
			std::vector<uint32_t> cand((size_t)n * 6), live(n);
			for (uint32_t i = 0; i < n; ++i) { for (int c = 0; c < 6; ++c) cand[(size_t)i*6+c] = PoolVal(rng); live[i] = mode == 0 ? 0u : mode == 1 ? 1u : (rng() & 1); }
			Out a, b; bool ok = false;
			bool same = RunCase(cand, live, n, a, b, ok);
			CHECK(same && ok, "n=%u mode=%d same=%d ok=%d", n, mode, same, ok);
			if (ok) {
				uint32_t expect_live = 0; for (auto v : live) expect_live += v != 0;
				CHECK(a.count == expect_live, "n=%u count %u vs %u", n, a.count, expect_live);
				if (expect_live == 0) CHECK(a.merged[0] == 0x7f800000u && a.merged[3] == 0xff800000u, "empty merged sentinel n=%u", n);
			}
		}
	}
	// signed zero exactness: min(-0,+0) = -0 bits, max(-0,+0) = +0 bits
	{
		std::vector<uint32_t> cand = {0x80000000u,0x00000000u,0x3f800000u, 0x80000000u,0x00000000u,0xbf800000u,
		                              0x00000000u,0x80000000u,0x40000000u, 0x00000000u,0x80000000u,0x40000000u};
		std::vector<uint32_t> live = {1, 1};
		Out a, b; bool ok = false; CHECK(RunCase(cand, live, 2, a, b, ok) && ok, "signzero run");
		CHECK(a.merged[0] == 0x80000000u && a.merged[1] == 0x80000000u, "min signed zero %08x %08x", a.merged[0], a.merged[1]);
		CHECK(a.merged[3] == 0x00000000u && a.merged[4] == 0x00000000u, "max signed zero %08x %08x", a.merged[3], a.merged[4]);
	}
	// NaN: live => both false, outputs untouched; dead => accepted, ignored
	{
		std::vector<uint32_t> cand = {0x7fc00001u,0,0,0,0,0, 0x3f800000u,0x3f800000u,0x3f800000u,0x40000000u,0x40000000u,0x40000000u};
		Out a, b; bool ok = true;
		std::vector<uint32_t> live_live = {1, 1};
		CHECK(RunCase(cand, live_live, 2, a, b, ok) && !ok, "live NaN must be rejected by both");
		CHECK(a.count == 0xdeadbeefu && a.merged[0] == 9, "live NaN outputs untouched");
		std::vector<uint32_t> live_dead = {0, 1};
		CHECK(RunCase(cand, live_dead, 2, a, b, ok) && ok && a.count == 1, "dead NaN ignored");
		// sNaN payload live also rejected
		cand[0] = 0x7f800001u; std::vector<uint32_t> l2 = {1, 0};
		CHECK(RunCase(cand, l2, 2, a, b, ok) && !ok, "live sNaN rejected");
	}
	// capacity: both refuse when cap < n
	{
		std::vector<uint32_t> cand(12, 0x3f800000u), live = {1, 1};
		Out a, b; bool ok = true; CHECK(RunCase(cand, live, 1, a, b, ok) && !ok, "over-capacity rejected");
	}
	// randomized stress, incl inf/denorm/zeros via pool, sizes up to 2000
	for (int trial = 0; trial < 300; ++trial) {
		uint32_t n = rng() % 2001;
		std::vector<uint32_t> cand((size_t)n * 6), live(n);
		for (uint32_t i = 0; i < n; ++i) { for (int c = 0; c < 6; ++c) cand[(size_t)i*6+c] = PoolVal(rng); live[i] = (rng() % 4) != 0; }
		Out a, b; bool ok = false;
		bool same = RunCase(cand, live, n, a, b, ok);
		CHECK(same && ok, "trial %d n=%u same=%d ok=%d", trial, n, same, ok);
	}
	// ValidateVisibilityDesc gates
	{
		VisibilityDesc d;
		d.candidate_buffer = FakeBuf(0x1000); d.candidate_offset_bytes = 0; d.candidate_capacity_records = 128;
		d.live_mask_buffer = FakeBuf(0x2000); d.live_mask_offset_bytes = 0; d.live_mask_capacity_words = 128;
		d.output_buffer = FakeBuf(0x3000); d.output_offset_bytes = 24; d.output_capacity_records = 128;
		d.header_buffer = FakeBuf(0x4000); d.count_offset_bytes = 0; d.merged_offset_bytes = 152; d.header_capacity_words = 64;
		d.count = 64; d.count_source = VisibilityCountSource::HostKnown;
		d.live_source = VisibilityLiveSource::GuestLivePredicateProvenEqual; d.live_nan_screened_proven = true; d.subgroup_size = 64;
		CHECK(ValidateVisibilityDesc(d) == VisibilityReject::None, "valid desc -> %s", VisibilityRejectName(ValidateVisibilityDesc(d)));
		VisibilityDesc e = d; e.live_nan_screened_proven = false; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::LiveNaNUnscreened, "nan gate");
		e = d; e.count_source = VisibilityCountSource::BufferWordUnverified; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::UnprovenCountSource, "count gate");
		e = d; e.live_source = VisibilityLiveSource::DerivedUnproven; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::UnprovenLiveSource, "live gate");
		e = d; e.count = 129; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::CountExceedsCandidateCapacity, "cap gate cand");
		e = d; e.live_mask_capacity_words = 10; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::CountExceedsMaskCapacity, "cap gate mask");
		e = d; e.output_offset_bytes = 4; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::RecordMisalignedOffset, "record align");
		e = d; e.candidate_offset_bytes = 2; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::MisalignedOffset, "word align cand");
		e = d; e.subgroup_size = 32; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::InvalidSubgroupSize, "subgroup gate");
		e = d; e.header_buffer = d.candidate_buffer; e.count_offset_bytes = 0; e.merged_offset_bytes = 152; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::PartialOverlap, "overlap header/cand");
		e = d; e.output_buffer = d.candidate_buffer; e.output_offset_bytes = 0; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::PartialOverlap, "overlap cand/out");
		e = d; e.merged_offset_bytes = 4 * 63; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::HeaderMergedOutOfRange, "merged range");
		e = d; e.count_offset_bytes = 4 * 64; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::HeaderCountOutOfRange, "count range");
		e = d; e.candidate_buffer = VK_NULL_HANDLE; CHECK(ValidateVisibilityDesc(e) == VisibilityReject::NullBuffer, "null gate");
	}
	// ---- order keys / NaN predicate ------------------------------------
	{
		// -inf < -max < -1 < -denorm < -0 < +0 < +denorm < 1 < max < +inf
		const uint32_t ordered[] = {0xff800000u, 0xff7fffffu, 0xbf800000u, 0x80000001u, 0x80000000u,
		                            0x00000000u, 0x00000001u, 0x3f800000u, 0x7f7fffffu, 0x7f800000u};
		bool monotonic = true;
		for (size_t i = 1; i < sizeof(ordered) / sizeof(ordered[0]); ++i) {
			monotonic = monotonic && VisibilityOrderKey(ordered[i - 1]) < VisibilityOrderKey(ordered[i]);
		}
		CHECK(monotonic, "order key monotonic chain");
		CHECK(VisibilityMinBits(0x80000000u, 0x00000000u) == 0x80000000u, "min(-0,+0) = -0 bits");
		CHECK(VisibilityMaxBits(0x80000000u, 0x00000000u) == 0x00000000u, "max(-0,+0) = +0 bits");
		CHECK(VisibilityMinBits(0x7f800000u, 0x3f800000u) == 0x3f800000u, "min(+inf,1) = 1");
		CHECK(VisibilityMaxBits(0xff800000u, 0xbf800000u) == 0xbf800000u, "max(-inf,-1) = -1");
		CHECK(VisibilityIsNaNBits(0x7fc00000u) && VisibilityIsNaNBits(0x7f800001u) && VisibilityIsNaNBits(0xffc12345u),
		      "qNaN/sNaN detected");
		CHECK(!VisibilityIsNaNBits(0x7f800000u) && !VisibilityIsNaNBits(0xff800000u) &&
		          !VisibilityIsNaNBits(0x7f7fffffu) && !VisibilityIsNaNBits(0u),
		      "inf/max-finite/zero not NaN");
		CHECK(VisibilityChunkCount(0) == 0 && VisibilityChunkCount(64) == 1 && VisibilityChunkCount(65) == 2,
		      "chunk count");
	}
	// ---- ExplainVisibilityDesc evidence (+ Ex alias agreement) ----------
	{
		VisibilityDesc d;
		d.candidate_buffer = FakeBuf(0x1000); d.candidate_capacity_records = 4;
		d.live_mask_buffer = FakeBuf(0x2000); d.live_mask_capacity_words = 4;
		d.output_buffer = FakeBuf(0x3000); d.output_offset_bytes = 24; d.output_capacity_records = 4;
		d.header_buffer = FakeBuf(0x4000); d.merged_offset_bytes = 152; d.header_capacity_words = 64;
		d.count = 3; d.count_source = VisibilityCountSource::HostKnown;
		d.live_source = VisibilityLiveSource::GuestLivePredicateProvenEqual; d.live_nan_screened_proven = true;
		d.subgroup_size = 0; // pipeline's (64)
		const uint32_t live[] = {1, 0, 7};
		const uint32_t cand[] = {0x3f800000u, 0, 0, 0x40000000u, 0, 0,              // rec0 live, clean
		                         0x7fc00000u, 0, 0, 0, 0, 0,                          // rec1 dead NaN: ignored
		                         0x3f800000u, 0x3f800000u, 0xffc00001u, 0, 0x7f800001u, 0}; // rec2 live NaN c2,c4
		const auto ev = ExplainVisibilityDesc(d, live, cand);
		CHECK(ev.proven && ev.reject == VisibilityReject::None && ev.reject == ValidateVisibilityDesc(d),
		      "evidence: valid desc proven (supplementary NaN screen never changes reject)");
		CHECK(ev.count == 3 && ev.chunk_count == 1 && ev.subgroup_size_used == 64 &&
		          ev.subgroup_size_required == kVisibilityRequiredSubgroupSize && ev.subgroup_proven,
		      "evidence: echoes + subgroup_used resolves 0 -> 64");
		CHECK(ev.count_proven && ev.count_within_candidate_capacity && ev.count_within_mask_capacity &&
		          ev.count_within_output_capacity && ev.count_source_proven && ev.live_source_proven &&
		          ev.live_nan_screened_proven,
		      "evidence: provenance/capacity flags");
		CHECK(ev.offsets_word_aligned && ev.offsets_record_aligned && ev.buffers_present && ev.offset_no_overflow &&
		          ev.header_count_in_range && ev.header_merged_in_range && ev.ranges_disjoint,
		      "evidence: sequential gate flags all set on proven desc");
		CHECK(ev.live_mask_popcount_valid && ev.live_mask_popcount == 2, "evidence: popcount over live words");
		CHECK(ev.live_nan_screen_valid && ev.any_live_nan && ev.first_live_nan_candidate == 2 &&
		          ev.first_live_nan_component == 2 && ev.live_nan_record_count == 1 &&
		          ev.live_nan_component_count == 2,
		      "evidence: live NaN located, dead NaN ignored");
		const auto alias = ValidateVisibilityDescEx(d, live, cand);
		CHECK(alias.reject == ev.reject && alias.proven == ev.proven && alias.live_mask_popcount == ev.live_mask_popcount &&
		          alias.first_live_nan_candidate == ev.first_live_nan_candidate &&
		          alias.chunk_count == ev.chunk_count,
		      "evidence: Ex alias agrees with Explain");
		// Supplementary screen does NOT promote the desc gate.
		{
			VisibilityDesc unscreened = d;
			unscreened.live_nan_screened_proven = false;
			const auto ev2 = ExplainVisibilityDesc(unscreened, live, cand);
			CHECK(!ev2.proven && ev2.reject == VisibilityReject::LiveNaNUnscreened, "evidence: unscreened gate");
			CHECK(ev2.live_mask_popcount == 2 && ev2.any_live_nan, "evidence: screen still reported when gate fails");
			CHECK(!ev2.ranges_disjoint && !ev2.buffers_present, "evidence: later sequential flags unset");
			CHECK(ev2.reject == ValidateVisibilityDesc(unscreened), "evidence: reject == ValidateVisibilityDesc");
		}
		// No arrays supplied: screens invalid, popcount vacuously invalid (count>0).
		{
			const auto ev3 = ExplainVisibilityDesc(d);
			CHECK(ev3.proven && !ev3.live_mask_popcount_valid && !ev3.live_nan_screen_valid && !ev3.any_live_nan &&
			          ev3.live_mask_popcount == 0 && ev3.first_live_nan_candidate == -1,
			      "evidence: no arrays -> screens invalid, desc still proven by its own gate");
		}
		// count==0: screens vacuously valid even with null arrays.
		{
			VisibilityDesc empty = d;
			empty.count = 0;
			const auto ev4 = ExplainVisibilityDesc(empty);
			CHECK(ev4.proven && ev4.live_mask_popcount_valid && ev4.live_nan_screen_valid && ev4.chunk_count == 0,
			      "evidence: count 0 vacuous screens");
		}
		// Aggregate reject agreement across single-field mutations.
		{
			VisibilityDesc m = d;
			m.subgroup_size = 32;
			CHECK(ExplainVisibilityDesc(m, live, cand).reject == VisibilityReject::InvalidSubgroupSize, "evidence: subgroup reject");
			m = d; m.live_source = VisibilityLiveSource::Unknown;
			CHECK(ExplainVisibilityDesc(m).reject == VisibilityReject::UnprovenLiveSource, "evidence: live-source reject");
			m = d; m.count = 99;
			const auto evm = ExplainVisibilityDesc(m);
			CHECK(evm.reject == VisibilityReject::CountExceedsCandidateCapacity && !evm.count_proven &&
			          !evm.count_within_candidate_capacity && evm.count_within_output_capacity == false,
			      "evidence: over-capacity flags");
		}
	}
	// ---- ProbeVisibilitySlotLayout ---------------------------------------
	{
		const uint32_t pinf = 0x7f800000u, ninf = 0xff800000u;
		std::vector<uint32_t> words;
		auto slot = [&](uint32_t sentinel, const uint32_t (&rec)[6]) {
			words.push_back(sentinel);
			words.push_back(0xdead0000u); words.push_back(0xdead0001u); words.push_back(0xdead0002u);
			for (uint32_t w : rec) words.push_back(w);
			words.push_back(0xfade0000u); words.push_back(0xfade0001u);
		}; // 12 words per slot (default stride)
		const uint32_t live_rec[6] = {0x3f800000u, 0, 0, 0x40000000u, 0, 0};
		const uint32_t dead_rec[6] = {pinf, pinf, pinf, ninf, ninf, ninf}; // identity but slot0 sentinel30 -> NOT terminator by itself? slot1 below
		const uint32_t nan_rec[6] = {0, 0x7fc00000u, 0, 0, 0, 0};
		const uint32_t term_rec[6] = {pinf, pinf, pinf, ninf, ninf, ninf};
		slot(7u, live_rec);
		const uint32_t finite_rec[6] = {0x3f800000u, 0, 0, 0x40000000u, 0, 0};
		slot(kVisibilitySlotSentinel30, finite_rec); // sentinel, non-identity record: dead candidate
		slot(1u, nan_rec);                           // live with NaN
		(void)dead_rec;
		slot(kVisibilitySlotSentinelMinusOne, term_rec); // terminator
		for (int i = 0; i < 5; ++i) words.push_back(0x99990000u + (uint32_t)i); // trailing partial slot
		const auto probe = ProbeVisibilitySlotLayout(words.data(), (uint32_t)words.size());
		CHECK(probe.classification == VisibilitySlotLayoutClass::Terminated && probe.terminated &&
		          probe.terminator_slot == 3 && probe.candidate_count == 3,
		      "probe: terminated at slot 3");
		CHECK(probe.live_popcount == 2 && probe.sentinel_popcount == 1 && probe.slots_scanned == 4 &&
		          probe.trailing_words == 5,
		      "probe: popcounts/trailing");
		CHECK(probe.first_slot_present && probe.first_slot_sentinel_word == 7u && probe.first_slot_is_live &&
		          !probe.first_slot_is_sentinel,
		      "probe: first slot live");
		CHECK(probe.any_live_nan && probe.first_live_nan_slot == 2 && probe.first_live_nan_component == 1 &&
		          probe.live_nan_record_count == 1 && probe.live_nan_component_count == 1,
		      "probe: live NaN located");
		// No terminator: drop the last complete slot (keep 3 slots + trailing).
		const auto probe2 = ProbeVisibilitySlotLayout(words.data(), 3 * 12 + 5);
		CHECK(probe2.classification == VisibilitySlotLayoutClass::NoTerminator && probe2.candidate_count == 3 &&
		          probe2.live_popcount == 2 && probe2.sentinel_popcount == 1 && !probe2.terminated,
		      "probe: no-terminator counts all complete slots");
		// Short buffer / null / bad layouts.
		CHECK(ProbeVisibilitySlotLayout(words.data(), 11).classification == VisibilitySlotLayoutClass::NoCompleteSlot,
		      "probe: short buffer no complete slot");
		CHECK(ProbeVisibilitySlotLayout(nullptr, 0).classification == VisibilitySlotLayoutClass::NoCompleteSlot,
		      "probe: null+0 no complete slot");
		CHECK(ProbeVisibilitySlotLayout(nullptr, 12).classification == VisibilitySlotLayoutClass::InvalidInput,
		      "probe: null+nonzero invalid input");
		{
			VisibilitySlotLayout bad;
			bad.stride_words = 9; // record (offset 4 + 6) exceeds stride
			CHECK(ProbeVisibilitySlotLayout(words.data(), (uint32_t)words.size(), bad).classification ==
			          VisibilitySlotLayoutClass::InvalidLayout,
			      "probe: record overflow invalid layout");
			bad.stride_words = 12;
			bad.sentinel_word_offset = 5; // inside record [4,10)
			CHECK(ProbeVisibilitySlotLayout(words.data(), (uint32_t)words.size(), bad).classification ==
			          VisibilitySlotLayoutClass::InvalidLayout,
			      "probe: sentinel inside record invalid layout");
			bad.sentinel_word_offset = 0;
			bad.stride_words = 0;
			CHECK(ProbeVisibilitySlotLayout(words.data(), (uint32_t)words.size(), bad).classification ==
			          VisibilitySlotLayoutClass::InvalidLayout,
			      "probe: zero stride invalid layout");
		}
		CHECK(std::strcmp(VisibilitySlotLayoutClassName(VisibilitySlotLayoutClass::Terminated), "terminated") == 0,
		      "probe: class name");
	}
	std::printf("VISIBILITY_HOST_TEST pass=%d fail=%d spirv_words=%zu\n", g_pass, g_fail, (size_t)kVisibilitySpirVCount);
	return g_fail == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_VISIBILITY_TEST_MAIN
