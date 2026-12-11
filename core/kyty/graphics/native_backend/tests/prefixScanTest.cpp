// Host-only regression tests for the prefix-scan native module: count
// provenance/capacity gates, the exclusive-scan host models (serial
// reference vs 64-chunk model, incl. in-place aliasing), the host
// preamble plan (init/merge branches, magic + merge-NaN screens, common
// tail), the GPU-preamble CPU simulation status gates, and overlap
// composition. No Vulkan device: fake handles only, pure host logic.
//
// The whole file is guarded by NATIVE_BACKEND_PREFIX_SCAN_TEST_MAIN
// because core/kyty/CMakeLists.txt globs graphics/**/*.cpp into kyty_gpu:
// without the guard this TU would put a second main() into the library.
// The standalone tests/CMakeLists.txt defines the macro for this target.

#include "graphics/native_backend/prefixScan.h"

#ifdef NATIVE_BACKEND_PREFIX_SCAN_TEST_MAIN

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using namespace Libs::Graphics::NativeBackend;

int g_checks   = 0;
int g_failures = 0;

void Check(bool ok, const char* what) {
	++g_checks;
	if (!ok) {
		++g_failures;
		std::fprintf(stderr, "native_backend_prefix_scan: FAIL: %s\n", what);
	}
}

uint32_t FB(float f) {
	uint32_t v = 0;
	std::memcpy(&v, &f, sizeof(v));
	return v;
}

VkBuffer FakeBuf(uintptr_t v) { return reinterpret_cast<VkBuffer>(v); }

// Deterministic LCG (no <random> state surprises across libstdc++ versions
// for the value stream itself; the scan values only need wrapping u32s).
uint32_t Next(uint32_t& state) {
	state = state * 2654435761u + 12345u;
	return state >> 8;
}

constexpr uint32_t kPinf  = 0x7f800000u;
constexpr uint32_t kNinf  = 0xff800000u;
constexpr uint32_t kNeg1  = 0xffffffffu;

// A 64-word A struct with the header words the preamble reads set.
void MakeA(uint32_t* a, uint32_t a24, uint32_t count, uint32_t magic) {
	std::memset(a, 0, 64 * sizeof(uint32_t));
	for (uint32_t i = 0; i < 64; ++i) a[i] = 0x1000u + i;
	a[24 / 4]  = a24;
	a[28 / 4]  = 0x22022068u;
	a[108 / 4] = count;
	a[144 / 4] = 5;
	a[148 / 4] = 7;
	a[236 / 4] = magic;
	a[240 / 4] = magic;
}

} // namespace

int main() {
	// ---- chunk geometry -------------------------------------------------
	Check(PrefixScanChunkCount(0) == 0, "chunk count 0");
	Check(PrefixScanChunkCount(1) == 1 && PrefixScanChunkCount(64) == 1, "chunk count 1..64");
	Check(PrefixScanChunkCount(65) == 2 && PrefixScanChunkCount(128) == 2, "chunk count 65..128");
	Check(PrefixScanChunkCount(129) == 3, "chunk count 129");
	Check(kPrefixScanPreambleRowBaseOffsetBytes == 64, "preamble row base +64 (idxen)");

	// ---- count validation: provenance first, then capacities, never clamp
	{
		const auto proven = PrefixScanCountSource::HostKnown;
		Check(ValidatePrefixScanCount(0, proven, 0, 0).proven, "count 0 proven source, 0 caps");
		Check(ValidatePrefixScanCount(8, proven, 8, 8).proven, "count == caps proven");
		Check(!ValidatePrefixScanCount(9, proven, 8, 100).proven &&
		          ValidatePrefixScanCount(9, proven, 8, 100).reject == PrefixScanReject::CountExceedsInputCapacity,
		      "input cap reject");
		Check(!ValidatePrefixScanCount(9, proven, 100, 8).proven &&
		          ValidatePrefixScanCount(9, proven, 100, 8).reject == PrefixScanReject::CountExceedsOutputCapacity,
		      "output cap reject");
		for (auto src : {PrefixScanCountSource::Unknown, PrefixScanCountSource::BufferWord108Unverified}) {
			const auto v = ValidatePrefixScanCount(1, src, 100, 100);
			Check(!v.proven && v.reject == PrefixScanReject::UnprovenCountSource, "unproven source reject");
		}
		for (auto src : {PrefixScanCountSource::BufferWord108HostVerified,
		                 PrefixScanCountSource::DescriptorNumRecordsProvenEqual}) {
			Check(ValidatePrefixScanCount(1, src, 100, 100).proven, "proven source accepted");
		}
		const auto bad = ValidatePrefixScanCount(1, static_cast<PrefixScanCountSource>(99), 100, 100);
		Check(!bad.proven && bad.reject == PrefixScanReject::UnprovenCountSource, "bogus source reject");
		(void)FakeBuf(0x1000);
	}

	// ---- exclusive scan: reference vs chunked model, disjoint + in-place
	for (uint32_t n : {0u, 1u, 2u, 63u, 64u, 65u, 127u, 128u, 129u, 255u, 1000u, 4097u}) {
		uint32_t state = 0x817d1234u + n;
		std::vector<uint32_t> in(n);
		for (uint32_t& v : in) v = Next(state);
		if (n > 3) {
			in[0] = 0xffffffffu; // wrapping-sum edge
			in[1] = 0u;
			in[2] = 0x80000000u;
		}
		std::vector<uint32_t> ref(n, 0xaaaaaaaau), mod(n, 0xbbbbbbbbu);
		PrefixScanHostReference(in.data(), ref.data(), n);
		PrefixScanHostChunkedModel(in.data(), mod.data(), n);
		Check(ref == mod, "chunked model == reference (disjoint)");
		// Independent expected values for the first elements.
		if (n >= 3) {
			Check(ref[0] == 0 && ref[1] == in[0] && ref[2] == in[0] + in[1], "exclusive-scan head values");
		}
		std::vector<uint32_t> inplace = in;
		PrefixScanHostChunkedModel(inplace.data(), inplace.data(), n);
		Check(inplace == ref, "chunked model in-place == reference");
		std::vector<uint32_t> inplace_ref = in;
		PrefixScanHostReference(inplace_ref.data(), inplace_ref.data(), n);
		Check(inplace_ref == ref, "reference in-place == reference");
	}
	PrefixScanHostReference(nullptr, nullptr, 5); // must not crash
	PrefixScanHostChunkedModel(nullptr, nullptr, 5);

	// ---- SCAN-OPT: subgroup plumbing (4..64) differential --------------
	// The GPU pipeline gate stays 64; these check the host MODEL against the
	// serial oracle for every power-of-two wave size in the reference range.
	{
		Check(kPrefixScanMinSubgroupSize == 4 && kPrefixScanMaxSubgroupSize == 64,
		      "SCAN-OPT subgroup range is [4,64]");
		Check(kPrefixScanRequiredSubgroupSize == 64 && kPrefixScanWorkgroupSize == 64,
		      "SCAN-OPT GPU pipeline gate remains wave64");
		const uint32_t valid_sizes[] {4u, 8u, 16u, 32u, 64u};
		for (uint32_t w : valid_sizes) {
			Check(PrefixScanIsValidSubgroupSize(w), "SCAN-OPT power-of-two 4..64 is valid");
			uint32_t expected_log = 0;
			for (uint32_t v = w; v > 1; v >>= 1) ++expected_log;
			Check(PrefixScanLaneLog(w) == expected_log, "SCAN-OPT laneLog == log2(size)");
			Check(PrefixScanLaneLog(w) ==
			          (w == 4 ? 2u : w == 8 ? 3u : w == 16 ? 4u : w == 32 ? 5u : 6u),
			      "SCAN-OPT laneLog exact values");
			Check(PrefixScanChunkCountForSubgroup(0, w) == 0 &&
			          PrefixScanChunkCountForSubgroup(w, w) == 1 &&
			          PrefixScanChunkCountForSubgroup(w + 1, w) == 2 &&
			          PrefixScanChunkCountForSubgroup(1000, w) == (1000u - 1u) / w + 1u,
			      "SCAN-OPT chunk count for subgroup");
		}
		for (uint32_t w : {0u, 1u, 2u, 3u, 5u, 6u, 7u, 33u, 63u, 65u, 128u}) {
			Check(!PrefixScanIsValidSubgroupSize(w), "SCAN-OPT non-power-of-two/out-of-range invalid");
		}
		Check(PrefixScanChunkCountForSubgroup(7, 0) == 0, "SCAN-OPT chunk count zero subgroup");

		const uint32_t subgroup_counts[] {0u,  1u,  2u,  3u,  4u,  5u,  7u,  8u,   9u,   15u, 16u, 17u,
		                                  31u, 32u, 33u, 63u, 64u, 65u, 127u, 128u, 129u, 255u, 256u, 257u,
		                                  511u, 512u, 513u, 1000u, 4097u};
		for (uint32_t w : valid_sizes) {
			for (uint32_t n : subgroup_counts) {
				uint32_t              state = 0x5ca90000u + w * 131u + n;
				std::vector<uint32_t> in(n);
				for (uint32_t& v : in) v = Next(state);
				if (n > 3) {
					in[0] = 0xffffffffu;
					in[1] = 0u;
					in[2] = 0x80000000u;
				}
				std::vector<uint32_t> ref(n);
				PrefixScanHostReference(in.data(), ref.data(), n);
				std::vector<uint32_t> mod(n, 0xdeadc0deu);
				PrefixScanHostChunkedModel(in.data(), mod.data(), n, w);
				Check(mod == ref, "SCAN-OPT chunked model == reference (subgroup, disjoint)");
				std::vector<uint32_t> inplace = in;
				PrefixScanHostChunkedModel(inplace.data(), inplace.data(), n, w);
				Check(inplace == ref, "SCAN-OPT chunked model == reference (subgroup, in-place)");
			}
		}
		// The 3-argument form is exactly the 64-wide form.
		{
			uint32_t              state = 0x64u;
			std::vector<uint32_t> in(777);
			for (uint32_t& v : in) v = Next(state);
			std::vector<uint32_t> fixed(777), wide(777);
			PrefixScanHostChunkedModel(in.data(), fixed.data(), 777);
			PrefixScanHostChunkedModel(in.data(), wide.data(), 777, 64);
			Check(fixed == wide, "SCAN-OPT 3-arg model == 64-wide model");
		}
		// Invalid subgroup size is a no-op (same contract as a null span).
		{
			std::vector<uint32_t> buf(16, 0xabcdef01u);
			const std::vector<uint32_t> before = buf;
			for (uint32_t bad : {0u, 1u, 2u, 3u, 5u, 63u, 65u}) {
				PrefixScanHostChunkedModel(buf.data(), buf.data(), 16, bad);
			}
			Check(buf == before, "SCAN-OPT invalid subgroup size is a no-op");
		}
	}

	// ---- SCAN-OPT: vectorized wave-scan host model (GPUPrefixSums shape) --
	// Host-only model: no GPU shader is changed by this (the embedded
	// prefixScan.comp stays scalar until a GPU shadow-compare round exists).
	{
		const uint32_t vec_counts[] {0u,  1u,  2u,  3u,  4u,  5u,  63u,  64u,  65u,  127u, 128u, 129u,
		                             255u, 256u, 257u, 511u, 512u, 513u, 1000u, 1024u, 1025u, 4097u};
		for (uint32_t w : {4u, 8u, 16u, 32u, 64u}) {
			for (uint32_t v : {1u, 2u, 4u}) {
				for (uint32_t n : vec_counts) {
					uint32_t              state = 0x7ec70000u + w * 17u + v * 131u + n;
					std::vector<uint32_t> in(n);
					for (uint32_t& value : in) value = Next(state);
					if (n > 3) {
						in[0] = 0xffffffffu;
						in[1] = 0xffffffffu;
						in[2] = 3u;
					}
					std::vector<uint32_t> ref(n);
					PrefixScanHostReference(in.data(), ref.data(), n);
					std::vector<uint32_t> out(n, 0x0badf00du);
					PrefixScanHostVectorizedChunkedModel(in.data(), out.data(), n, w, v);
					Check(out == ref, "SCAN-OPT vectorized model == reference (disjoint)");
					std::vector<uint32_t> inplace = in;
					PrefixScanHostVectorizedChunkedModel(inplace.data(), inplace.data(), n, w, v);
					Check(inplace == ref, "SCAN-OPT vectorized model == reference (in-place)");
				}
			}
			// V==1 degenerates to the scalar chunked model for every wave size.
			for (uint32_t n : {0u, 1u, 65u, 256u, 1000u}) {
				uint32_t              state = 0x11110000u + n;
				std::vector<uint32_t> in(n);
				for (uint32_t& value : in) value = Next(state);
				std::vector<uint32_t> scalar(n), vectorized(n);
				PrefixScanHostChunkedModel(in.data(), scalar.data(), n, w);
				PrefixScanHostVectorizedChunkedModel(in.data(), vectorized.data(), n, w, 1);
				Check(scalar == vectorized, "SCAN-OPT V==1 vectorized == scalar chunked");
			}
		}
		// Vectorized chunk geometry: chunk = subgroup * elements_per_lane.
		{
			std::vector<uint32_t> in(64 * 4 + 1, 1u);
			std::vector<uint32_t> out(in.size(), 0u);
			PrefixScanHostVectorizedChunkedModel(in.data(), out.data(), static_cast<uint32_t>(in.size()), 64, 4);
			Check(out[0] == 0 && out[255] == 255u && out[256] == 256u,
			      "SCAN-OPT vectorized 256-element chunk carry");
		}
		// Invalid arguments are no-ops.
		{
			std::vector<uint32_t> buf(16, 0x12345678u);
			const std::vector<uint32_t> before = buf;
			PrefixScanHostVectorizedChunkedModel(buf.data(), buf.data(), 16, 64, 0);
			PrefixScanHostVectorizedChunkedModel(buf.data(), buf.data(), 16, 3, 4);
			Check(buf == before, "SCAN-OPT vectorized invalid args are no-ops");
		}
	}

	// ---- preamble plan: init branch ------------------------------------
	{
		uint32_t a[64];
		MakeA(a, /*a24=*/0x10, /*count=*/8, /*magic=*/0x1234); // init, s2 set
		PrefixScanPreamblePlan plan;
		PrefixScanReject       reject = PrefixScanReject::InvalidArgument;
		Check(ComputePrefixScanPreamble(a, nullptr, &plan, &reject), "init plan computes without rows");
		Check(reject == PrefixScanReject::None && plan.ok && !plan.merge && plan.scan_enabled,
		      "init plan flags");
		Check(plan.count == 8 && plan.b_pre_copy_bytes == kPrefixScanPreambleInitBytes, "init plan count/copy");
		Check(plan.b_pre_out[0] == kNeg1 && plan.b_pre_out[3] == kNeg1 && plan.b_pre_out[28] == kNeg1,
		      "init -1 rows");
		Check(plan.b_pre_out[4] == kPinf && plan.b_pre_out[7] == kNinf && plan.b_pre_out[8] == kNinf &&
		          plan.b_pre_out[11] == kPinf && plan.b_pre_out[12] == kPinf && plan.b_pre_out[15] == kNinf,
		      "init inf rows");
		// Common tail.
		Check(plan.a_out[144 / 4] == 0 && plan.a_out[148 / 4] == 12, "tail A+144 sum");
		Check(plan.a_out[24 / 4] == ((0x10u & 0x9fffffffu) | 0x40000000u), "tail A+24 mask/or");
		Check(plan.a_out[128 / 4] == (0x1234u << 2) && plan.a_out[132 / 4] == 1 && plan.a_out[136 / 4] == 1,
		      "tail A+128 s2 words");
		Check(plan.a_out[160 / 4] == kPinf && plan.a_out[164 / 4] == kNinf && plan.a_out[172 / 4] == kNinf,
		      "tail A+160 init phis");
		Check(plan.a_out[240 / 4] == 0 && plan.a_out[192 / 4] == 0 && plan.a_out[196 / 4] == 37 &&
		          plan.a_out[224 / 4] == 0 && plan.a_out[228 / 4] == 0,
		      "tail zero/37 words");
		Check(plan.a_out[108 / 4] == 8, "tail leaves count word untouched");
	}

	// ---- preamble plan: merge branch -----------------------------------
	{
		uint32_t a[64];
		MakeA(a, /*a24=*/0x800, /*count=*/4, /*magic=*/0x77); // merge, s2 clear
		uint32_t rows[28];
		for (uint32_t i = 0; i < 28; ++i) rows[i] = FB(static_cast<float>(i % 4 + 1)); // {1,2,3,4} per row
		rows[1] = 0; // mask row: c1 -> -1
		PrefixScanPreamblePlan plan;
		Check(ComputePrefixScanPreamble(a, rows, &plan, nullptr), "merge plan computes");
		Check(plan.ok && plan.merge && !plan.scan_enabled && plan.b_pre_copy_bytes == 16, "merge plan flags");
		Check(plan.b_pre_out[0] == FB(1.0f) && plan.b_pre_out[1] == kNeg1 && plan.b_pre_out[2] == FB(3.0f),
		      "merge mask row (0 -> -1)");
		Check(plan.b_pre_out[4] == rows[4] && plan.b_pre_out[27] == rows[27], "merge rows copied through");
		// MIN3/MAX3 phis for the uniform {1,2,3,4} rows (exact values in the
		// derivation comment of prefixScan.cpp ComputePrefixScanPreamble).
		Check(plan.a_out[160 / 4] == FB(1.0f) && plan.a_out[164 / 4] == FB(4.0f) &&
		          plan.a_out[168 / 4] == FB(3.0f) && plan.a_out[172 / 4] == FB(4.0f),
		      "merge A+160 phis");
		Check(plan.a_out[152 / 4] == FB(1.0f) && plan.a_out[156 / 4] == FB(2.0f), "merge A+144 phis");
		Check(plan.a_out[132 / 4] == 0 && plan.a_out[136 / 4] == 0, "merge s2 words 0");

		// NaN screens: rows feeding MIN3/MAX3 (words >= 4) must reject;
		// a NaN bit pattern in the mask row (words 0..3) must not.
		PrefixScanReject reject = PrefixScanReject::None;
		uint32_t        nan_rows[28];
		std::memcpy(nan_rows, rows, sizeof(rows));
		nan_rows[5] = 0x7fc00000u;
		PrefixScanPreamblePlan bad_plan;
		Check(!ComputePrefixScanPreamble(a, nan_rows, &bad_plan, &reject) &&
		          reject == PrefixScanReject::MergeInputNaN && !bad_plan.ok,
		      "merge NaN in MIN3/MAX3 row rejects");
		std::memcpy(nan_rows, rows, sizeof(rows));
		nan_rows[0] = 0x7fc00000u; // mask-row only
		Check(ComputePrefixScanPreamble(a, nan_rows, &bad_plan, nullptr), "merge NaN in mask row tolerated");
		// Null merge rows / null inputs.
		reject = PrefixScanReject::None;
		Check(!ComputePrefixScanPreamble(a, nullptr, &bad_plan, &reject) &&
		          reject == PrefixScanReject::InvalidPreamblePlan,
		      "merge null rows reject");
		Check(!ComputePrefixScanPreamble(nullptr, rows, &bad_plan, nullptr), "null A rejects");
		Check(!ComputePrefixScanPreamble(a, rows, nullptr, nullptr), "null out rejects");
	}

	// ---- preamble plan: magic gate -------------------------------------
	{
		uint32_t a[64];
		MakeA(a, 0x10, 1, 0x1111);
		a[240 / 4] = 0x2222;
		PrefixScanPreamblePlan plan;
		plan.ok = true; // must be cleared on failure
		PrefixScanReject reject = PrefixScanReject::None;
		Check(!ComputePrefixScanPreamble(a, nullptr, &plan, &reject) &&
		          reject == PrefixScanReject::MagicPairMismatch && !plan.ok,
		      "magic mismatch rejects, plan not ok");
		Check(std::strcmp(PrefixScanRejectName(PrefixScanReject::MagicPairMismatch), "magic-pair-mismatch") == 0,
		      "reject name");
	}

	// ---- overlap composition -------------------------------------------
	{
		uint32_t a[64];
		MakeA(a, 0x10, 8, 0x1234);
		PrefixScanPreamblePlan plan;
		Check(ComputePrefixScanPreamble(a, nullptr, &plan, nullptr), "overlap: init plan");
		const PrefixScanPreamblePlan plain = plan;
		ApplyPrefixScanPreambleOverlap(&plan, 64); // eff rows inside A+64..191
		bool agree = true;
		for (uint32_t w = 16; w < 16 + kPrefixScanPreambleInitBytes / 4; ++w) {
			if (plan.a_out[w] != plan.b_pre_out[w - 16]) agree = false;
		}
		Check(agree, "overlap: both images patched to guest-order final values");
		Check(plan.a_out[144 / 4] == plain.a_out[144 / 4] && plan.b_pre_out[(144 - 64) / 4] == plain.a_out[144 / 4],
		      "overlap: tail-written word wins");
		Check(plan.a_out[80 / 4] == plain.b_pre_out[(80 - 64) / 4], "overlap: B_pre-written word wins");
		PrefixScanPreamblePlan untouched = plain;
		ApplyPrefixScanPreambleOverlap(&untouched, 65); // misaligned -> no-op
		Check(std::memcmp(&untouched, &plain, sizeof(plain)) == 0, "overlap: misaligned rel is no-op");
		ApplyPrefixScanPreambleOverlap(nullptr, 64); // must not crash
	}

	// ---- GPU-preamble CPU simulation: status gates ---------------------
	{
		// Flat span: A at word 0 (64 words), B_pre eff rows at word 128.
		std::vector<uint32_t> flat(256, 0x9e370000u);
		for (uint32_t i = 0; i < 256; ++i) flat[i] += i * 2654435761u;
		MakeA(flat.data(), 0x10, 8, 0x1234);
		flat[32 / 4] = 448; // qword(A+32) nominal: eff(512) - 64
		flat[36 / 4] = 0;
		flat[80 / 4] = 0x1000;
		flat[84 / 4] = 0;
		const uint32_t a16_before = flat[16 / 4];

		PrefixScanPreambleGpuInputs in;
		in.host_count             = 8;
		in.scan_capacity_elems    = 1024;
		in.host_q32               = 448;
		in.host_q80               = 0x1000;
		in.predicted_scan_enabled = true;
		in.bpre_eff_rel_a_bytes   = 512;

		std::vector<uint32_t> sim = flat;
		Check(SimulatePrefixScanPreambleGpu(sim.data(), sim.size(), 0, in) == kPrefixScanPreambleStatusOk,
		      "gpu-sim init: status ok");
		Check(sim[16 / 4] == a16_before, "gpu-sim init: A+16 preserved");
		Check(sim[128] == kNeg1 && sim[128 + 4] == kPinf, "gpu-sim init: rows stored at eff base");
		Check(sim[24 / 4] == ((0x10u & 0x9fffffffu) | 0x40000000u), "gpu-sim init: tail applied");

		// Magic fail: no stores at all.
		{
			std::vector<uint32_t> copy = flat;
			copy[240 / 4] ^= 1;
			const std::vector<uint32_t> before = copy;
			Check(SimulatePrefixScanPreambleGpu(copy.data(), copy.size(), 0, in) ==
			          kPrefixScanPreambleStatusMagicFail &&
			          copy == before,
			      "gpu-sim magic fail: status, untouched");
		}
		// Pointer mismatch (host q32 != live): no stores.
		{
			auto bad = in;
			bad.host_q32 ^= 0x40;
			std::vector<uint32_t> copy = flat;
			const std::vector<uint32_t> before = copy;
			Check(SimulatePrefixScanPreambleGpu(copy.data(), copy.size(), 0, bad) ==
			          kPrefixScanPreambleStatusPointerMismatch &&
			          copy == before,
			      "gpu-sim pointer mismatch: status, untouched");
		}
		// Out-of-span geometry: pointer mismatch, untouched.
		{
			auto bad = in;
			bad.bpre_eff_rel_a_bytes = 1 << 20;
			std::vector<uint32_t> copy = flat;
			Check(SimulatePrefixScanPreambleGpu(copy.data(), copy.size(), 0, bad) ==
			          kPrefixScanPreambleStatusPointerMismatch,
			      "gpu-sim out-of-span: status");
		}
		// Null span pointer.
		Check(SimulatePrefixScanPreambleGpu(nullptr, 256, 0, in) == kPrefixScanPreambleStatusPointerMismatch,
		      "gpu-sim null span: status");
		// Soft divergences: stores still run, status bits set.
		{
			auto soft = in;
			soft.host_count = 1; // live is 8
			std::vector<uint32_t> copy = flat;
			const uint32_t st = SimulatePrefixScanPreambleGpu(copy.data(), copy.size(), 0, soft);
			Check(st == kPrefixScanPreambleStatusCountMismatch && copy == sim,
		      "gpu-sim count mismatch: stores still guest-exact");
		}
		{
			auto soft = in;
			soft.predicted_scan_enabled = false; // live s2 = 1
			std::vector<uint32_t> copy = flat;
			const uint32_t st = SimulatePrefixScanPreambleGpu(copy.data(), copy.size(), 0, soft);
			Check(st == kPrefixScanPreambleStatusScanEnableMismatch && copy == sim,
		      "gpu-sim s2 mismatch: stores still guest-exact");
		}
		// Merge NaN gate (a24 merge branch, NaN in a MIN3/MAX3 row, no stores).
		{
			std::vector<uint32_t> mflat = flat;
			MakeA(mflat.data(), 0x800, 4, 0x1234);
			mflat[32 / 4] = 448;
			mflat[36 / 4] = 0;
			mflat[80 / 4] = 0x1000; // match minputs.host_q80 (MakeA filled 0x1000+word)
			mflat[84 / 4] = 0;
			mflat[128 + 5] = 0x7fc00000u;
			const std::vector<uint32_t> before = mflat;
			auto minputs = in;
			minputs.host_count             = 4;
			minputs.predicted_scan_enabled = false;
			Check(SimulatePrefixScanPreambleGpu(mflat.data(), mflat.size(), 0, minputs) ==
			          kPrefixScanPreambleStatusMergeNaN &&
			          mflat == before,
			      "gpu-sim merge NaN: status, untouched");
		}
	}

	// ---- branch-aware evidence: ClassifyPrefixScanBranchEvidence --------
	// A+24 semantics (prefixScan.h): init iff (int32_t)(w0<<20)>0, i.e.
	// bit11 (0x800) clear AND low12 bits nonzero (upper bits are shifted
	// out); scan_enabled (s2) iff bit4 (0x10); scan runs iff s2 && count!=0.
	{
		auto classify = [](uint32_t a24, uint32_t cnt, PrefixScanCountSource src, uint32_t in_cap,
		                   uint32_t out_cap) {
			uint32_t a[64];
			MakeA(a, a24, cnt, 0x77);
			PrefixScanBranchEvidence ev{};
			Check(ClassifyPrefixScanBranchEvidence(a, 64, src, in_cap, out_cap, &ev),
			      "classify: evidence produced from 64-word snapshot");
			return ev;
		};
		struct Row {
			uint32_t                  a24;
			uint32_t                  count;
			PrefixScanPreambleBranch  preamble;
			PrefixScanExecutionBranch execution;
			bool                      scan_enabled;
			bool                      scan_will_run;
			uint32_t                  b_pre_copy;
		};
		const Row rows[] = {
		    {0x10u, 8, PrefixScanPreambleBranch::Init, PrefixScanExecutionBranch::InitPlusScan, true, true, 128},
		    {0x01u, 8, PrefixScanPreambleBranch::Init, PrefixScanExecutionBranch::InitOnly, false, false, 128},
		    {0x10u, 0, PrefixScanPreambleBranch::Init, PrefixScanExecutionBranch::InitOnly, true, false, 128},
		    {0x810u, 8, PrefixScanPreambleBranch::Merge, PrefixScanExecutionBranch::MergePlusScan, true, true, 16},
		    {0x800u, 8, PrefixScanPreambleBranch::Merge, PrefixScanExecutionBranch::MergeOnly, false, false, 16},
		    {0x810u, 0, PrefixScanPreambleBranch::Merge, PrefixScanExecutionBranch::MergeOnly, true, false, 16},
		    {0x000u, 8, PrefixScanPreambleBranch::Merge, PrefixScanExecutionBranch::MergeOnly, false, false, 16},
		    {0x7ffu, 3, PrefixScanPreambleBranch::Init, PrefixScanExecutionBranch::InitPlusScan, true, true, 128},
		    {0xffffffffu, 5, PrefixScanPreambleBranch::Merge, PrefixScanExecutionBranch::MergePlusScan, true, true, 16},
		    {0xfffff000u, 5, PrefixScanPreambleBranch::Merge, PrefixScanExecutionBranch::MergeOnly, false, false, 16},
		};
		for (const Row& r : rows) {
			const auto ev = classify(r.a24, r.count, PrefixScanCountSource::HostKnown, 100, 100);
			Check(ev.preamble_branch == r.preamble && ev.execution_branch == r.execution,
			      "classify matrix: preamble/execution branch");
			Check(ev.scan_enabled == r.scan_enabled && ev.scan_will_run == r.scan_will_run,
			      "classify matrix: s2 / scan_will_run");
			Check(ev.count == r.count && ev.count_source == PrefixScanCountSource::HostKnown &&
			          ev.count_proven() && ev.count_validation.proven &&
			          ev.count_validation.reject == PrefixScanReject::None,
			      "classify matrix: count echoed, proven within caps");
			Check(ev.proofs.magic_pair_equal && ev.proofs.count_source_proven &&
			          ev.proofs.count_within_input_capacity && ev.proofs.count_within_output_capacity &&
			          ev.proofs.scan_capacity_sufficient,
			      "classify matrix: all proofs pass");
			Check(ev.b_pre_span_bytes == kPrefixScanPreambleInitBytes && ev.b_pre_copy_bytes == r.b_pre_copy &&
			          ev.b_scan_span_bytes == (r.scan_will_run ? uint64_t{r.count} * 4u : 0u) &&
			          ev.a_words_valid,
			      "classify matrix: spans/copy/a_words_valid");
		}
		Check(std::strcmp(PrefixScanExecutionBranchName(PrefixScanExecutionBranch::InitPlusScan), "init+scan") == 0 &&
		          std::strcmp(PrefixScanExecutionBranchName(PrefixScanExecutionBranch::MergeOnly), "merge-only") == 0 &&
		          std::strcmp(PrefixScanPreambleBranchName(PrefixScanPreambleBranch::Init), "init") == 0 &&
		          std::strcmp(PrefixScanCountSourceName(PrefixScanCountSource::HostKnown), "host-known") == 0,
		      "classify: branch/source names");
		// Magic proof is independent of the count/branch classification:
		// evidence is still produced, only the proof flag flips.
		{
			uint32_t a[64];
			MakeA(a, 0x10, 8, 0x77);
			a[240 / 4] = 0x78;
			PrefixScanBranchEvidence ev{};
			Check(ClassifyPrefixScanBranchEvidence(a, 64, PrefixScanCountSource::HostKnown, 100, 100, &ev) &&
			          !ev.proofs.magic_pair_equal && ev.proofs.count_source_proven && ev.count_proven() &&
			          ev.execution_branch == PrefixScanExecutionBranch::InitPlusScan,
			      "classify: magic mismatch flips only magic proof");
		}
		// Count sources: proof flag and validation move together, raw
		// capacity proofs stay honest even for unproven sources.
		for (auto src : {PrefixScanCountSource::Unknown, PrefixScanCountSource::BufferWord108Unverified,
		                 static_cast<PrefixScanCountSource>(99)}) {
			const auto ev = classify(0x10, 8, src, 100, 100);
			Check(!ev.proofs.count_source_proven && !ev.count_proven() &&
			          ev.count_validation.reject == PrefixScanReject::UnprovenCountSource &&
			          ev.proofs.count_within_input_capacity && ev.proofs.count_within_output_capacity &&
			          ev.proofs.scan_capacity_sufficient && ev.proofs.magic_pair_equal,
			      "classify: unproven source, raw caps still sufficient");
		}
		for (auto src : {PrefixScanCountSource::BufferWord108HostVerified,
		                 PrefixScanCountSource::DescriptorNumRecordsProvenEqual, PrefixScanCountSource::HostKnown}) {
			const auto ev = classify(0x10, 8, src, 100, 100);
			Check(ev.proofs.count_source_proven && ev.count_proven(), "classify: proven source");
		}
		// Capacity failures on a scan-running branch.
		{
			auto ev = classify(0x10, 9, PrefixScanCountSource::HostKnown, 8, 100);
			Check(!ev.proofs.count_within_input_capacity && ev.proofs.count_within_output_capacity &&
			          !ev.proofs.scan_capacity_sufficient &&
			          ev.count_validation.reject == PrefixScanReject::CountExceedsInputCapacity,
			      "classify: input cap fail on scan branch");
			ev = classify(0x10, 9, PrefixScanCountSource::HostKnown, 100, 8);
			Check(ev.proofs.count_within_input_capacity && !ev.proofs.count_within_output_capacity &&
			          !ev.proofs.scan_capacity_sufficient &&
			          ev.count_validation.reject == PrefixScanReject::CountExceedsOutputCapacity,
			      "classify: output cap fail on scan branch");
		}
		// caps=0 no-scan vacuous truth: scan_capacity_sufficient is true
		// (no scan will run) even though count>0 fails both raw caps AND
		// count_validation still rejects -- the axes are deliberately
		// separate so callers apply branch-appropriate policy.
		for (uint32_t a24 : {0x01u, 0x800u}) {
			const auto ev = classify(a24, 8, PrefixScanCountSource::HostKnown, 0, 0);
			Check(!ev.scan_will_run && !ev.proofs.count_within_input_capacity &&
			          !ev.proofs.count_within_output_capacity && ev.proofs.scan_capacity_sufficient &&
			          ev.b_scan_span_bytes == 0 && !ev.count_proven() &&
			          ev.count_validation.reject == PrefixScanReject::CountExceedsInputCapacity,
			      "classify: caps=0 no-scan vacuous capacity proof");
		}
		{
			const auto ev = classify(0x10, 0, PrefixScanCountSource::HostKnown, 0, 0);
			Check(ev.scan_enabled && !ev.scan_will_run && ev.proofs.count_within_input_capacity &&
			          ev.proofs.scan_capacity_sufficient && ev.count_proven(),
			      "classify: count==0 caps=0 proven, no scan");
			const auto run = classify(0x10, 8, PrefixScanCountSource::HostKnown, 0, 0);
			Check(run.scan_will_run && !run.proofs.scan_capacity_sufficient,
			      "classify: caps=0 scan-running is not vacuous");
		}
		// Short / null refusal: false and *out reset to Unknown/empty.
		{
			uint32_t a[64];
			MakeA(a, 0x10, 8, 0x77);
			for (uint32_t words : {0u, 1u, 63u}) {
				PrefixScanBranchEvidence ev{};
				ev.preamble_branch  = PrefixScanPreambleBranch::Init;
				ev.execution_branch = PrefixScanExecutionBranch::InitPlusScan;
				ev.count            = 999;
				ev.count_source     = PrefixScanCountSource::HostKnown;
				ev.proofs.magic_pair_equal = true;
				ev.b_pre_span_bytes        = 123;
				ev.a_words_valid           = true;
				Check(!ClassifyPrefixScanBranchEvidence(a, words, PrefixScanCountSource::HostKnown, 100, 100, &ev) &&
				          ev.preamble_branch == PrefixScanPreambleBranch::Unknown &&
				          ev.execution_branch == PrefixScanExecutionBranch::Unknown && ev.count == 0 &&
				          ev.count_source == PrefixScanCountSource::Unknown && !ev.proofs.magic_pair_equal &&
				          !ev.proofs.scan_capacity_sufficient && ev.b_pre_span_bytes == 0 &&
				          ev.b_pre_copy_bytes == 0 && ev.b_scan_span_bytes == 0 && !ev.a_words_valid &&
				          !ev.scan_enabled && !ev.scan_will_run && !ev.count_proven(),
				      "classify: short snapshot refused, evidence reset");
			}
			PrefixScanBranchEvidence ev{};
			Check(!ClassifyPrefixScanBranchEvidence(nullptr, 64, PrefixScanCountSource::HostKnown, 100, 100, &ev) &&
			          ev.preamble_branch == PrefixScanPreambleBranch::Unknown && ev.count == 0,
			      "classify: null A refused");
			Check(!ClassifyPrefixScanBranchEvidence(a, 64, PrefixScanCountSource::HostKnown, 100, 100, nullptr),
			      "classify: null out refused, no crash");
			std::vector<uint32_t> big(128, 0);
			std::memcpy(big.data(), a, sizeof(a));
			Check(ClassifyPrefixScanBranchEvidence(big.data(), 128, PrefixScanCountSource::HostKnown, 100, 100, &ev) &&
			          ev.a_words_valid && ev.count == 8,
			      "classify: longer-than-64 snapshot accepted");
		}
	}

	// ---- expected B_scan words: ComputeExpectedPrefixScanBScanWords -----
	{
		for (uint32_t n = 0; n <= 65; ++n) {
			uint32_t state = 0x1234567u + n * 2654435761u;
			std::vector<uint32_t> in(n);
			for (uint32_t& v : in) v = Next(state);
			if (n > 3) {
				in[0] = 0xffffffffu;
				in[1] = 0xffffffffu;
				in[2] = 3u;
			}
			std::vector<uint32_t> ref(n, 0xaaaaaaaau);
			PrefixScanHostReference(in.data(), ref.data(), n);
			// Disjoint, exact-size spans.
			std::vector<uint32_t> out(n, 0xbbbbbbbbu);
			Check(ComputeExpectedPrefixScanBScanWords(std::span<const uint32_t>(in.data(), in.size()), n,
			                                          std::span<uint32_t>(out.data(), out.size())) &&
			          out == ref,
			      "expected BScan: disjoint == reference (0..65)");
			// Oversized spans: tail entries at/after count untouched,
			// oversized input ignored beyond count.
			std::vector<uint32_t> in_big = in;
			in_big.push_back(0xdeadbeefu);
			in_big.push_back(0xcafef00du);
			std::vector<uint32_t> out_big(n + 3, 0x5a5a5a5au);
			const bool big_ok = ComputeExpectedPrefixScanBScanWords(
			    std::span<const uint32_t>(in_big.data(), in_big.size()), n,
			    std::span<uint32_t>(out_big.data(), out_big.size()));
			bool head_ok = true;
			for (uint32_t i = 0; i < n; ++i) head_ok = head_ok && out_big[i] == ref[i];
			Check(big_ok && head_ok && out_big[n] == 0x5a5a5a5au && out_big[n + 1] == 0x5a5a5a5au &&
			          out_big[n + 2] == 0x5a5a5a5au,
			      "expected BScan: tail untouched");
			// Exact in-place aliasing.
			std::vector<uint32_t> inplace = in;
			Check(ComputeExpectedPrefixScanBScanWords(std::span<const uint32_t>(inplace.data(), inplace.size()), n,
			                                          std::span<uint32_t>(inplace.data(), inplace.size())) &&
			          inplace == ref,
			      "expected BScan: in-place alias == reference");
		}
		{
			const std::vector<uint32_t> wrap_in{0xffffffffu, 0xffffffffu, 3u};
			std::vector<uint32_t>       out(3, 0xeeeeeeeeu);
			Check(ComputeExpectedPrefixScanBScanWords(wrap_in, 3, out) && out[0] == 0 && out[1] == 0xffffffffu &&
			          out[2] == 0xfffffffeu,
			      "expected BScan: wrapping sums");
		}
		// Too-short refusals write nothing (either span).
		{
			const std::vector<uint32_t> in8(8, 7u);
			std::vector<uint32_t>       out4(4, 0xa5a5a5a5u);
			const std::vector<uint32_t> out4_before = out4;
			Check(!ComputeExpectedPrefixScanBScanWords(std::span<const uint32_t>(in8.data(), in8.size()), 5,
			                                           std::span<uint32_t>(out4.data(), out4.size())) &&
			          out4 == out4_before,
			      "expected BScan: short output refused, writes nothing");
			const std::vector<uint32_t> in4(4, 7u);
			std::vector<uint32_t>       out8(8, 0xa5a5a5a5u);
			const std::vector<uint32_t> out8_before = out8;
			Check(!ComputeExpectedPrefixScanBScanWords(std::span<const uint32_t>(in4.data(), in4.size()), 5,
			                                           std::span<uint32_t>(out8.data(), out8.size())) &&
			          out8 == out8_before,
			      "expected BScan: short input refused, writes nothing");
			std::vector<uint32_t> out_valid(4, 0xa5a5a5a5u);
			const uint32_t*     null_words = nullptr;
			Check(!ComputeExpectedPrefixScanBScanWords(std::span<const uint32_t>(null_words, 4), 4,
			                                           std::span<uint32_t>(out_valid.data(), out_valid.size())) &&
			          out_valid == std::vector<uint32_t>(4, 0xa5a5a5a5u),
			      "expected BScan: null input data refused, writes nothing");
		}
		// count==0 always succeeds and writes nothing.
		Check(ComputeExpectedPrefixScanBScanWords(std::span<const uint32_t>{}, 0, std::span<uint32_t>{}),
		      "expected BScan: count 0 empty spans");
		{
			std::vector<uint32_t> out(3, 0x5a5a5a5au);
			Check(ComputeExpectedPrefixScanBScanWords(std::span<const uint32_t>{}, 0,
			                                          std::span<uint32_t>(out.data(), out.size())) &&
			          out == std::vector<uint32_t>(3, 0x5a5a5a5au),
			      "expected BScan: count 0 leaves output untouched");
		}
	}

	// ---- PREFIX-FIX1: run-6799 A+24 word + A-compare discriminator -----
	// Guest asm tail is (w & 0x9fffffff) | 0x40000000 (V_AND_OR_B32 at
	// 0x2a0, store offset=24 at 0x2dc); the evidenced input word
	// 0x22022168 (init: bit11 clear, low12=0x168!=0; s2 bit4 clear, so
	// init-only, no scan) maps to native 0x42022168. A one-word
	// mismatch signature is exactly this tail word; the discriminator
	// must instead report the run-6799 signature (guest still ident)
	// as eq_ident_only, never neither.
	{
		uint32_t a[64];
		MakeA(a, /*a24=*/0x22022168u, /*count=*/2, /*magic=*/0x1234);
		PrefixScanPreamblePlan plan;
		Check(ComputePrefixScanPreamble(a, nullptr, &plan, nullptr), "PREFIX-FIX1: 6799-word plan computes");
		Check(plan.ok && !plan.merge && !plan.scan_enabled && plan.count == 2,
		      "PREFIX-FIX1: 6799 word is init-only (s2 clear)");
		Check(plan.a_out[24 / 4] == 0x42022168u, "PREFIX-FIX1: tail maps 0x22022168 -> 0x42022168");

		// Native post-state via the GPU-preamble CPU simulation on the
		// ident snapshot (q32=0 geometry: B_pre eff rows at A+64).
		std::vector<uint32_t> native_post(a, a + 64);
		PrefixScanPreambleGpuInputs sim_in;
		sim_in.host_count             = 2;
		sim_in.scan_capacity_elems    = 1024;
		sim_in.host_q32               = 0;
		sim_in.host_q80               = 0;
		sim_in.predicted_scan_enabled = false;
		sim_in.bpre_eff_rel_a_bytes   = 64;
		// MakeA filled A+32/A+80 from its pattern; zero the qword lanes
		// so live qwords match the host gates above.
		native_post[32 / 4] = 0;
		native_post[36 / 4] = 0;
		native_post[80 / 4] = 0;
		native_post[84 / 4] = 0;
		std::vector<uint32_t> ident_snapshot = native_post;
		Check(SimulatePrefixScanPreambleGpu(native_post.data(), native_post.size(), 0, sim_in) ==
		          kPrefixScanPreambleStatusOk,
		      "PREFIX-FIX1: gpu-sim on 6799 ident snapshot ok");
		Check(native_post[24 / 4] == 0x42022168u, "PREFIX-FIX1: gpu-sim tail word");

		// Guest still at ident (pre-state): every native-written change
		// is eq_ident_only, nothing is neither.
		const auto pre = ClassifyPrefixScanACompare(ident_snapshot.data(), ident_snapshot.data(),
		                                            native_post.data(), 64);
		Check(pre.word_count == 64 && pre.eq_native + pre.eq_ident_only + pre.neither == 64,
		      "PREFIX-FIX1: pre-state partition sums to word_count");
		Check(pre.neither == 0 && pre.eq_ident_only == pre.mismatched() && pre.mismatched() > 1,
		      "PREFIX-FIX1: pre-state signature (ident-only, multi-word)");
		Check(ident_snapshot[24 / 4] == 0x22022168u && pre.eq_ident_only >= 1,
		      "PREFIX-FIX1: w6 counts as ident-only in pre-state");

		// Guest landed (guest == native post): all eq_native.
		const auto landed = ClassifyPrefixScanACompare(ident_snapshot.data(), native_post.data(),
		                                               native_post.data(), 64);
		Check(landed.eq_native == 64 && landed.mismatched() == 0 && landed.neither == 0,
		      "PREFIX-FIX1: landed signature (all eq_native)");

		// Hypothetical single-word native-formula bug: guest == post
		// everywhere except w6, where guest differs from both ident
		// and native -> exactly one neither, at the tail word.
		std::vector<uint32_t> guest_bug = native_post;
		guest_bug[24 / 4] = 0x22022168u ^ 0x20000000u; // neither ident (bit29 flip) nor native
		const auto bug = ClassifyPrefixScanACompare(ident_snapshot.data(), guest_bug.data(),
		                                            native_post.data(), 64);
		Check(bug.mismatched() == 1 && bug.neither == 1 && bug.eq_ident_only == 0,
		      "PREFIX-FIX1: single-word bug signature is one neither");

		// Null spans: empty discrimination, mismatched() stays sane.
		const auto none = ClassifyPrefixScanACompare(nullptr, ident_snapshot.data(), native_post.data(), 64);
		Check(none.word_count == 0 && none.mismatched() == 0, "PREFIX-FIX1: null ident -> empty");
	}

	// ---- PREFIX-ACT2: artifact classifier (pure predicate) --------------
	// The renderer classifies a Wait-proven shadow compare as ARTIFACT when
	// the guest A image is still the record-time pre-state, every mismatch
	// is in A, and the A partition has no third state. These cases pin the
	// predicate (and the honest limit) independently of the renderer.
	{
		std::vector<uint32_t> ident(64), guest(64), native(64);
		for (uint32_t i = 0; i < 64; ++i) ident[i] = guest[i] = native[i] = 0x1000u + i;
		native[6]  = 0x42022168u; // native wrote the A tail, guest did not
		native[39] = 0xdead0001u;

		// Documented artifact signature: guest still pre-state, A-only.
		Check(ClassifyPrefixScanArtifact(ident.data(), guest.data(), native.data(), 64, 2, 0, 0),
		      "PREFIX-ACT2: guest pre-state + A-only mismatch -> artifact");

		// HONEST LIMIT: the SAME signature is produced by a native bug that
		// fails to write where the guest preserves input. The classifier
		// reports artifact=true for both -- it documents the shape, it does
		// NOT prove native correctness. Keep this test so the limit stays
		// visible if the predicate is ever "tightened" incorrectly.
		Check(ClassifyPrefixScanArtifact(ident.data(), guest.data(), native.data(), 64, 2, 0, 0),
		      "PREFIX-ACT2: native-wrong-while-guest-pre-state also artifacts (documented limit)");

		// neither > 0: guest moved to a third state -> not an artifact.
		std::vector<uint32_t> third = guest;
		third[6] = 0xdeadbeefu;
		Check(!ClassifyPrefixScanArtifact(ident.data(), third.data(), native.data(), 64, 2, 0, 0),
		      "PREFIX-ACT2: neither>0 -> not artifact");

		// Any mismatch outside A -> real defect, not artifact.
		Check(!ClassifyPrefixScanArtifact(ident.data(), guest.data(), native.data(), 64, 1, 1, 0),
		      "PREFIX-ACT2: B_pre region mismatch -> not artifact");
		Check(!ClassifyPrefixScanArtifact(ident.data(), guest.data(), native.data(), 64, 1, 0, 1),
		      "PREFIX-ACT2: B_scan region mismatch -> not artifact");

		// Guest != ident on a mismatched word (guest landed/differs) -> not
		// an artifact even though the region bookkeeping is A-only.
		std::vector<uint32_t> moved = guest;
		moved[7] = 0x7777u;
		Check(!ClassifyPrefixScanArtifact(ident.data(), moved.data(), native.data(), 64, 2, 0, 0),
		      "PREFIX-ACT2: guest!=ident -> not artifact");

		// Degenerate inputs.
		Check(!ClassifyPrefixScanArtifact(ident.data(), guest.data(), native.data(), 0, 2, 0, 0),
		      "PREFIX-ACT2: zero A words -> false");
		Check(!ClassifyPrefixScanArtifact(ident.data(), guest.data(), ident.data(), 64, 0, 0, 0),
		      "PREFIX-ACT2: no mismatch -> false");
		Check(!ClassifyPrefixScanArtifact(nullptr, guest.data(), native.data(), 64, 2, 0, 0),
		      "PREFIX-ACT2: null ident -> false");
	}

	// =====================================================================
	// PREFIX-DIFF-TEST: focused differential validation of the native
	// prefix-scan module against an INDEPENDENT reference-semantics oracle
	// defined here (test-only, never production code):
	//   * scan oracle     = the guest serial dependency chain (one wrapping
	//                       add per element), written as a plain loop;
	//   * preamble oracle = "capture guest registers -> compute expected
	//                       values -> replay stores in guest order" over a
	//                       flat word image, so A/B_pre aliasing composes
	//                       exactly as the guest's sequential stores do.
	// The native side under test is SimulatePrefixScanPreambleGpu (the CPU
	// mirror of prefixScanPreamble.comp) + PrefixScanHostChunkedModel (the
	// CPU mirror of prefixScan.comp). Pure host logic: no Vulkan device.
	// Evidence level: host-model equivalence -- a necessary condition, not
	// GPU execution evidence. A runtime KYTY_PREFIXSCAN_REPLACE flip still
	// needs a hardware shadow-compare run with a clean B_scan region,
	// because only that executes the actual SPIR-V.
	// =====================================================================
	{
		constexpr uint32_t kPinf  = 0x7f800000u;
		constexpr uint32_t kNinf  = 0xff800000u;
		constexpr uint32_t kNeg1  = 0xffffffffu;
		constexpr uint32_t kAOff  = 64;      // A struct word offset in the flat span
		constexpr uint32_t kBScanOff = 512;  // B_scan word offset (preamble stores never reach it)
		constexpr uint32_t kFlatWords = kBScanOff + 1056;

		// ---- oracle helpers ------------------------------------------------
		auto fbits = [](float f) { uint32_t v = 0; std::memcpy(&v, &f, sizeof(v)); return v; };
		auto fval  = [](uint32_t v) { float f = 0.0f; std::memcpy(&f, &v, sizeof(f)); return f; };
		auto is_nan_bits = [](uint32_t v) {
			return (v & 0x7f800000u) == 0x7f800000u && (v & 0x007fffffu) != 0u;
		};
		// GCN V_MIN_F32/V_MAX_F32 on non-NaN operands: IEEE ordering via the
		// host fmin/fmax with the +-0 tie rule stated explicitly (min -> -0,
		// max -> +0), independently of the production bit-level helpers.
		auto oracle_min = [&](uint32_t a, uint32_t b) {
			const float fa = fval(a), fb = fval(b);
			if (fa == 0.0f && fb == 0.0f) return ((a | b) & 0x80000000u) != 0u ? 0x80000000u : 0u;
			return fbits(std::fmin(fa, fb));
		};
		auto oracle_max = [&](uint32_t a, uint32_t b) {
			const float fa = fval(a), fb = fval(b);
			if (fa == 0.0f && fb == 0.0f) return (a & b & 0x80000000u) != 0u ? 0x80000000u : 0u;
			return fbits(std::fmax(fa, fb));
		};
		auto oracle_min3 = [&](uint32_t a, uint32_t b, uint32_t c) { return oracle_min(oracle_min(a, b), c); };
		auto oracle_max3 = [&](uint32_t a, uint32_t b, uint32_t c) { return oracle_max(oracle_max(a, b), c); };

		// Serial reference scan: the guest loop, one dependent add per element.
		auto serial_scan = [](const uint32_t* in, uint32_t* out, uint32_t n) {
			uint32_t acc = 0;
			for (uint32_t i = 0; i < n; ++i) {
				const uint32_t v = in[i];
				out[i]           = acc;
				acc += v;
			}
		};

		struct OraclePreambleResult {
			uint32_t status = 0;
			bool     stored = false;
		};

		// Independent model of prefixScanPreamble.comp over a flat image.
		auto oracle_preamble = [&](uint32_t* flat, uint64_t flat_words, uint32_t a_word_offset,
		                           const PrefixScanPreambleGpuInputs& in) -> OraclePreambleResult {
			OraclePreambleResult res;
			if (flat == nullptr || (in.bpre_eff_rel_a_bytes & 3) != 0) {
				res.status = kPrefixScanPreambleStatusPointerMismatch;
				return res;
			}
			const int64_t abase = a_word_offset;
			const int64_t bbase = abase + in.bpre_eff_rel_a_bytes / 4;
			if (abase < 0 || bbase < 0 || abase + 64 > static_cast<int64_t>(flat_words) ||
			    bbase + 32 > static_cast<int64_t>(flat_words)) {
				res.status = kPrefixScanPreambleStatusPointerMismatch;
				return res;
			}
			uint32_t* a = flat + abase;
			uint32_t* b = flat + bbase;
			// Guest loads: every header scalar and every merge row is captured
			// BEFORE the first store (A and B_pre may alias in the same span).
			const uint32_t a24 = a[6], a28 = a[7], a144 = a[36], a148 = a[37];
			const uint32_t magic0 = a[59], magic1 = a[60], live_count = a[27];
			const uint64_t q32 = uint64_t {a[8]} | uint64_t {a[9]} << 32u;
			const uint64_t q80 = uint64_t {a[20]} | uint64_t {a[21]} << 32u;
			const bool     s2   = (a24 & 16u) != 0;
			const bool     init = static_cast<int32_t>(a24 << 20u) > 0;
			if (magic0 != magic1) {
				res.status = kPrefixScanPreambleStatusMagicFail;
				return res;
			}
			if (q32 != in.host_q32 || q80 != in.host_q80) {
				res.status = kPrefixScanPreambleStatusPointerMismatch;
				return res;
			}
			uint32_t status = 0;
			if (live_count != in.host_count || (s2 && live_count > in.scan_capacity_elems)) {
				status |= kPrefixScanPreambleStatusCountMismatch;
			}
			if (s2 != in.predicted_scan_enabled) status |= kPrefixScanPreambleStatusScanEnableMismatch;

			uint32_t rows[28];
			for (uint32_t i = 0; i < 28; ++i) rows[i] = b[i];

			uint32_t phi144_c2 = kPinf, phi144_c3 = kPinf;
			uint32_t phi160[4] {kPinf, kNinf, kNinf, kNinf};
			if (init) {
				// Effective-row sentinels (eff+0..eff+112), replayed in guest
				// store order nom0, nom112, nom16, nom32, nom48, nom64, nom80, nom96.
				const uint32_t sentinel[8][4] {
				    {kNeg1, kNeg1, kNeg1, kNeg1}, {kPinf, kPinf, kPinf, kNinf},
				    {kNinf, kNinf, kPinf, kPinf}, {kPinf, kNinf, kNinf, kNinf},
				    {kPinf, kPinf, kPinf, kNinf}, {kNinf, kNinf, kPinf, kPinf},
				    {kPinf, kNinf, kNinf, kNinf}, {kNeg1, kNeg1, kNeg1, kNeg1}};
				const uint32_t order[8] {0u, 7u, 1u, 2u, 3u, 4u, 5u, 6u};
				for (uint32_t s = 0; s < 8; ++s) {
					for (uint32_t c = 0; c < 4; ++c) b[order[s] * 4u + c] = sentinel[order[s]][c];
				}
			} else {
				for (uint32_t i = 4; i < 28; ++i) {
					if (is_nan_bits(rows[i])) {
						res.status = kPrefixScanPreambleStatusMergeNaN;
						return res;
					}
				}
				// Exact guest asm MIN3/MAX3 register flow (0x200-0x28c).
				const uint32_t m_a = oracle_min3(rows[12], kPinf, rows[6]);
				const uint32_t m_b = oracle_min3(rows[11], kPinf, rows[5]);
				const uint32_t m_c = oracle_min3(rows[10], kPinf, rows[4]);
				const uint32_t x_a = oracle_max3(rows[15], kNinf, rows[9]);
				const uint32_t x_b = oracle_max3(rows[14], kNinf, rows[8]);
				const uint32_t x_c = oracle_max3(rows[13], kNinf, rows[7]);
				phi160[0] = oracle_min3(rows[24], m_a, rows[18]);
				phi144_c3 = oracle_min3(rows[23], m_b, rows[17]);
				phi144_c2 = oracle_min3(rows[22], m_c, rows[16]);
				phi160[3] = oracle_max3(rows[27], x_a, rows[21]);
				phi160[2] = oracle_max3(rows[26], x_b, rows[20]);
				phi160[1] = oracle_max3(rows[25], x_c, rows[19]);
				for (uint32_t c = 0; c < 4; ++c) b[c] = rows[c] != 0 ? rows[c] : kNeg1;
			}
			// Common tail, guest store order, register values.
			a[36] = 0; a[37] = a144 + a148; a[38] = phi144_c2; a[39] = phi144_c3;
			a[6] = (a24 & 0x9fffffffu) | 0x40000000u; a[7] = a28;
			a[32] = magic0 << 2u; a[33] = s2 ? 1u : 0u; a[34] = s2 ? 1u : 0u;
			a[40] = phi160[0]; a[41] = phi160[1]; a[42] = phi160[2]; a[43] = phi160[3];
			a[60] = 0;
			a[48] = 0; a[49] = 37; a[50] = 0; a[51] = 0;
			a[56] = 0; a[57] = 0; a[58] = 0; a[59] = 0;
			res.status = status;
			res.stored = true;
			return res;
		};

		// ---- scan differential: chunked native model vs serial oracle ------
		// SCAN-SPINE: chunk-boundary +/-1 counts (63/64/65, 127/128/129,
		// 255/256/257, 511/512/513) exercise the cross-chunk carry at every
		// remainder class; 1024 is a 16-chunk exact multiple.
		const uint32_t diff_counts[] {0u, 1u, 2u, 5u, 63u, 64u, 65u, 127u, 128u,
		                              129u, 255u, 256u, 257u, 511u, 512u, 513u, 1024u};
		constexpr uint32_t kDiffCountCount =
		    static_cast<uint32_t>(sizeof(diff_counts) / sizeof(diff_counts[0]));

		auto fill_bscan = [&](uint32_t* dst, uint32_t pattern, uint32_t count, uint32_t seed) {
			uint32_t state = seed | 1u;
			for (uint32_t i = 0; i < count; ++i) {
				uint32_t value = 0;
				switch (pattern) {
					case 0: value = i + 1u; break;                        // sequential
					case 1: value = 0xffffffffu - (i % 3u); break;        // large / wrap
					case 2: {                                            // float bit patterns incl -1/-2/-0/NaN bits
						const uint32_t fp[8] {0xbf800000u, 0x3f800000u, 0xc0000000u, 0x80000000u,
						                      0x7f800000u, 0xff800000u, 0x7fc00001u, 0x4f000000u};
						value = fp[i % 8u];
						break;
					}
					default: value = Next(state); break;                   // deterministic pseudo-random
				}
				dst[i] = value;
			}
		};

		for (uint32_t count : diff_counts) {
			for (uint32_t pattern = 0; pattern < 4; ++pattern) {
				std::vector<uint32_t> input(count);
				fill_bscan(input.data(), pattern, count, 0x1234u + count * 0x9e3779b9u);
				std::vector<uint32_t> reference(count);
				serial_scan(input.data(), reference.data(), count);
				std::vector<uint32_t> disjoint(count, 0xa5a5a5a5u);
				PrefixScanHostChunkedModel(input.data(), disjoint.data(), count);
				std::vector<uint32_t> inplace = input;
				PrefixScanHostChunkedModel(inplace.data(), inplace.data(), count);
				std::vector<uint32_t> expected(count, 0x5a5a5a5au);
				const bool expected_ok = ComputeExpectedPrefixScanBScanWords(
				    std::span<const uint32_t>(input.data(), input.size()), count,
				    std::span<uint32_t>(expected.data(), expected.size()));
				bool ok = expected_ok;
				for (uint32_t i = 0; i < count; ++i) {
					ok = ok && disjoint[i] == reference[i] && inplace[i] == reference[i] &&
					     expected[i] == reference[i];
				}
				++g_checks;
				if (!ok) {
					++g_failures;
					std::fprintf(stderr, "PREFIX-DIFF scan mismatch count=%u pattern=%u\n", count, pattern);
				}
			}
		}

		// ---- SCAN-SPINE: carry-magnitude sweep at chunk boundaries --------
		// The cross-chunk carry is the only state shared between chunks, so a
		// divergence would show as a whole-chunk offset. Sweep every boundary
		// count (64*k and +/-1) with values that drive the carry through u32
		// wrap: all-max, descending-from-max, and max/1 alternating. Disjoint
		// and in-place must both equal the serial oracle.
		{
			const uint32_t boundary_counts[] {63u, 64u, 65u, 127u, 128u, 129u, 255u, 256u, 257u,
			                                  511u, 512u, 513u, 1023u, 1024u, 1025u};
			for (uint32_t n : boundary_counts) {
				for (uint32_t pattern = 0; pattern < 3; ++pattern) {
					std::vector<uint32_t> input(n);
					for (uint32_t i = 0; i < n; ++i) {
						switch (pattern) {
							case 0: input[i] = 0xffffffffu; break;          // carry wraps each chunk
							case 1: input[i] = 0xffffffffu - i; break;      // carry stays near max
							default: input[i] = (i & 1u) != 0 ? 0xffffffffu : 1u; break; // alternating wrap
						}
					}
					std::vector<uint32_t> reference(n);
					serial_scan(input.data(), reference.data(), n);
					std::vector<uint32_t> disjoint(n, 0xa5a5a5a5u);
					PrefixScanHostChunkedModel(input.data(), disjoint.data(), n);
					std::vector<uint32_t> inplace = input;
					PrefixScanHostChunkedModel(inplace.data(), inplace.data(), n);
					std::vector<uint32_t> expected(n, 0x5a5a5a5au);
					const bool expected_ok = ComputeExpectedPrefixScanBScanWords(
					    std::span<const uint32_t>(input.data(), input.size()), n,
					    std::span<uint32_t>(expected.data(), expected.size()));
					bool ok = expected_ok && disjoint == reference && inplace == reference && expected == reference;
					++g_checks;
					if (!ok) {
						++g_failures;
						std::fprintf(stderr, "PREFIX-DIFF carry boundary mismatch count=%u pattern=%u\n", n,
						             pattern);
					}
				}
			}
		}

		// ---- preamble + scan differential case runner ----------------------
		auto write_rows = [&](std::vector<uint32_t>& v, int64_t bbase, uint32_t mode, uint32_t seed) {
			for (uint32_t i = 0; i < 28; ++i) {
				uint32_t value = 0;
				if (mode == 0) {
					value = 0; // all-zero rows
				} else if (mode == 1) {
					const uint32_t sentinel[28] {kNeg1, kNeg1, kNeg1, kNeg1, kPinf, kPinf, kPinf, kNinf,
					                            kNinf, kNinf, kPinf, kPinf, kPinf, kNinf, kNinf, kNinf,
					                            kPinf, kPinf, kPinf, kNinf, kNinf, kNinf, kPinf, kPinf,
					                            kPinf, kNinf, kNinf, kNinf};
					value = sentinel[i]; // sentinel rows
				} else {
					value = (seed + i * 0x01010101u) ^ ((i & 1u) != 0 ? 0x80000000u : 0u);
					if (is_nan_bits(value)) value = 0x7f000000u; // keep merge stores running
				}
				v[static_cast<size_t>(bbase + i)] = value;
			}
		};

		auto compare_spans = [&](const uint32_t* native_words, const uint32_t* oracle_words, uint32_t word_count,
		                         const char* label, uint32_t case_id) -> uint32_t {
			++g_checks;
			uint32_t mismatches = 0;
			for (uint32_t i = 0; i < word_count; ++i) {
				if (native_words[i] != oracle_words[i]) {
					if (mismatches < 8) {
						std::fprintf(stderr,
						             "PREFIX-DIFF mismatch [%s case %u] word %u: native=0x%08x oracle=0x%08x\n",
						             label, case_id, i, native_words[i], oracle_words[i]);
					}
					++mismatches;
				}
			}
			if (mismatches != 0) ++g_failures;
			return mismatches;
		};

		auto run_case = [&](uint32_t case_id, uint32_t a24, int64_t rel_bytes, uint32_t count, uint64_t q32,
		                    uint64_t q80, uint32_t bpre_mode, uint32_t bscan_pattern, int32_t host_count_delta,
		                    bool flip_predicted, bool flip_q32, uint32_t scan_capacity) -> uint32_t {
			std::vector<uint32_t> flat(kFlatWords);
			const uint32_t bg = 0x9e370000u + case_id * 2654435761u;
			for (uint32_t i = 0; i < kFlatWords; ++i) flat[i] = bg + i * 0x01000193u;

			const int64_t bbase = static_cast<int64_t>(kAOff) + rel_bytes / 4;
			write_rows(flat, bbase, bpre_mode, bg ^ 0x5a5a5a5au);
			uint32_t* a = flat.data() + kAOff;
			a[6]  = a24;
			a[7]  = 0x22022068u;
			a[8]  = static_cast<uint32_t>(q32);
			a[9]  = static_cast<uint32_t>(q32 >> 32u);
			a[20] = static_cast<uint32_t>(q80);
			a[21] = static_cast<uint32_t>(q80 >> 32u);
			a[27] = count;
			a[36] = 5u;
			a[37] = 7u;
			a[59] = 0x1234u;
			a[60] = 0x1234u;
			fill_bscan(flat.data() + kBScanOff, bscan_pattern, count, bg);

			PrefixScanPreambleGpuInputs in;
			in.bpre_eff_rel_a_bytes   = rel_bytes;
			in.host_q32               = uint64_t {a[8]} | uint64_t {a[9]} << 32u;
			in.host_q80               = uint64_t {a[20]} | uint64_t {a[21]} << 32u;
			in.host_count             = static_cast<uint32_t>(static_cast<int64_t>(a[27]) + host_count_delta);
			in.predicted_scan_enabled = ((a[6] & 16u) != 0) != flip_predicted;
			in.scan_capacity_elems    = scan_capacity;
			if (flip_q32) in.host_q32 ^= 0x40ull;

			const bool            s2     = (a[6] & 16u) != 0;
			std::vector<uint32_t> native = flat;
			std::vector<uint32_t> oracle = flat;
			const uint32_t native_status =
			    SimulatePrefixScanPreambleGpu(native.data(), native.size(), kAOff, in);
			const OraclePreambleResult oracle_result =
			    oracle_preamble(oracle.data(), static_cast<uint64_t>(oracle.size()), kAOff, in);

			++g_checks;
			if (native_status != oracle_result.status) {
				++g_failures;
				std::fprintf(stderr, "PREFIX-DIFF status mismatch [case %u]: native=%u oracle=%u\n", case_id,
				             native_status, oracle_result.status);
			}
			// Hard gates must leave BOTH images untouched (checked before the scan runs).
			if (oracle_result.status == kPrefixScanPreambleStatusMagicFail ||
			    oracle_result.status == kPrefixScanPreambleStatusPointerMismatch ||
			    oracle_result.status == kPrefixScanPreambleStatusMergeNaN) {
				++g_checks;
				if (native != flat || oracle != flat) {
					++g_failures;
					std::fprintf(stderr, "PREFIX-DIFF hard gate stored words [case %u status %u]\n", case_id,
					             oracle_result.status);
				}
			}
			if (s2 && count != 0) {
				PrefixScanHostChunkedModel(native.data() + kBScanOff, native.data() + kBScanOff, count);
				serial_scan(oracle.data() + kBScanOff, oracle.data() + kBScanOff, count);
			}
			return compare_spans(native.data(), oracle.data(), kFlatWords, "preamble+scan", case_id);
		};

		// Oracle self-check: the documented init sentinels/tail, independent of
		// the native simulation (guards the oracle itself against bit rot).
		{
			std::vector<uint32_t> flat(kFlatWords, 0x11111111u);
			uint32_t*             a = flat.data() + kAOff;
			a[6] = 0x10u; a[27] = 3u; a[59] = a[60] = 0x77u;
			a[8] = a[9] = a[20] = a[21] = 0u;
			a[36] = 5u; a[37] = 7u;
			PrefixScanPreambleGpuInputs in;
			in.bpre_eff_rel_a_bytes   = 512;
			in.host_count             = 3;
			in.scan_capacity_elems    = 3;
			in.predicted_scan_enabled = true;
			const auto r = oracle_preamble(flat.data(), flat.size(), kAOff, in);
			Check(r.status == kPrefixScanPreambleStatusOk && a[40] == kPinf && a[41] == kNinf &&
			          a[42] == kNinf && a[43] == kNinf && a[32] == (0x77u << 2u) && a[33] == 1u &&
			          a[34] == 1u && a[36] == 0u && a[37] == 12u && a[48] == 0u && a[49] == 37u,
			      "PREFIX-DIFF oracle self-check: init tail/sentinels");
		}

		const uint32_t a24_rows[] {0x00000001u, 0x00000010u, 0x00000800u, 0x00000810u};
		const uint64_t q32_values[] {0u, 0x123456789abcdef0ull};
		const uint64_t q80_values[] {0u, 0xfedcba9876543210ull};

		// ---- full matrix: count x branch/s2 x q32 x q80 x B_pre x B_scan ----
		uint32_t case_id = 1;
		uint32_t matrix_cases = 0, matrix_mismatches = 0;
		uint32_t per_count_cases[kDiffCountCount] {}, per_count_mismatches[kDiffCountCount] {};
		for (uint32_t ci = 0; ci < kDiffCountCount; ++ci) {
			for (uint32_t a24 : a24_rows) {
				for (uint64_t q32 : q32_values) {
					for (uint64_t q80 : q80_values) {
						for (uint32_t bpre = 0; bpre < 3; ++bpre) {
							for (uint32_t bscan = 0; bscan < 4; ++bscan) {
								const uint32_t mism =
								    run_case(case_id++, a24, 64, diff_counts[ci], q32, q80, bpre, bscan, 0,
								             false, false, diff_counts[ci]);
								++matrix_cases;
								++per_count_cases[ci];
								matrix_mismatches += mism;
								per_count_mismatches[ci] += mism;
							}
						}
					}
				}
			}
		}

		// ---- overlap geometry: B_pre base swept across / around A -----------
		const int64_t  rel_values[] {-128, -64, 0, 32, 64, 128, 256, 512};
		const uint32_t overlap_counts[] {0u, 1u, 65u, 128u, 257u};
		uint32_t overlap_cases = 0, overlap_mismatches = 0;
		for (int64_t rel : rel_values) {
			for (uint32_t a24 : a24_rows) {
				for (uint32_t bpre = 0; bpre < 3; ++bpre) {
					for (uint32_t count : overlap_counts) {
						const uint32_t mism =
						    run_case(case_id++, a24, rel, count, 0x1111222233334444ull, 0xaaaabbbbccccddddu,
						             bpre, 3u, 0, false, false, count);
						++overlap_cases;
						overlap_mismatches += mism;
					}
				}
			}
		}

		// ---- gate/status variants (soft bits keep stores, hard gates do not)
		uint32_t gate_cases = 0, gate_mismatches = 0;
		gate_mismatches += run_case(case_id++, 0x10u, 64, 65u, 0u, 0u, 0u, 1u, +1, false, false, 65u); ++gate_cases;
		gate_mismatches += run_case(case_id++, 0x10u, 64, 65u, 0u, 0u, 2u, 2u, 0, true, false, 65u); ++gate_cases;
		gate_mismatches += run_case(case_id++, 0x10u, 64, 65u, 0u, 0u, 0u, 0u, 0, false, false, 64u); ++gate_cases;
		gate_mismatches += run_case(case_id++, 0x10u, 64, 8u, 0x1234u, 0u, 1u, 1u, 0, false, true, 8u); ++gate_cases;
		{
			// Merge NaN gate: rows far from A, a NaN in a MIN3/MAX3 row.
			std::vector<uint32_t> flat(kFlatWords, 0x3f800000u);
			uint32_t*             a = flat.data() + kAOff;
			a[6] = 0x800u; a[27] = 4u; a[59] = a[60] = 0x55u;
			a[8] = a[9] = a[20] = a[21] = 0u;
			const int64_t bbase = static_cast<int64_t>(kAOff) + 128; // rel 512 bytes: no A overlap
			for (uint32_t i = 0; i < 28; ++i) flat[static_cast<size_t>(bbase + i)] = 0x3f800000u;
			flat[static_cast<size_t>(bbase + 5)] = 0x7fc00000u;
			PrefixScanPreambleGpuInputs in;
			in.bpre_eff_rel_a_bytes = 512; in.host_count = 4; in.scan_capacity_elems = 4;
			in.predicted_scan_enabled = false;
			std::vector<uint32_t> native = flat, oracle = flat;
			const uint32_t ns = SimulatePrefixScanPreambleGpu(native.data(), native.size(), kAOff, in);
			const auto     os = oracle_preamble(oracle.data(), oracle.size(), kAOff, in);
			Check(ns == kPrefixScanPreambleStatusMergeNaN && os.status == kPrefixScanPreambleStatusMergeNaN,
			      "PREFIX-DIFF merge NaN: status");
			Check(native == flat && oracle == flat, "PREFIX-DIFF merge NaN: no stores on either side");
			gate_mismatches += compare_spans(native.data(), oracle.data(), kFlatWords, "merge-nan", case_id++);
			++gate_cases;
		}
		{
			// Magic-pair gate: both sides report status 1 and store nothing.
			std::vector<uint32_t> flat(kFlatWords, 0x3f800000u);
			uint32_t*             a = flat.data() + kAOff;
			a[6] = 0x10u; a[27] = 2u; a[59] = 0x55u; a[60] = 0x56u;
			a[8] = a[9] = a[20] = a[21] = 0u;
			PrefixScanPreambleGpuInputs in;
			in.bpre_eff_rel_a_bytes = 64; in.host_count = 2; in.scan_capacity_elems = 2;
			in.predicted_scan_enabled = true;
			std::vector<uint32_t> native = flat, oracle = flat;
			const uint32_t ns = SimulatePrefixScanPreambleGpu(native.data(), native.size(), kAOff, in);
			const auto     os = oracle_preamble(oracle.data(), oracle.size(), kAOff, in);
			Check(ns == kPrefixScanPreambleStatusMagicFail && os.status == kPrefixScanPreambleStatusMagicFail,
			      "PREFIX-DIFF magic pair: status");
			Check(native == flat && oracle == flat, "PREFIX-DIFF magic pair: no stores on either side");
			gate_mismatches += compare_spans(native.data(), oracle.data(), kFlatWords, "magic", case_id++);
			++gate_cases;
		}

		// ---- fixed-seed fuzz (N = 200), arbitrary geometry/fields -----------
		uint32_t fuzz_state      = 0x51edf00du;
		uint32_t fuzz_mismatches = 0;
		for (uint32_t t = 0; t < 200; ++t) {
			const uint32_t a24   = Next(fuzz_state);
			const uint32_t count = Next(fuzz_state) % 300u;
			// Sequence the LCG calls: two Next() in one unsequenced
			// expression would be UB (same object modified twice).
			uint64_t q32 = 0;
			if ((Next(fuzz_state) & 1u) != 0) {
				const uint32_t hi = Next(fuzz_state);
				const uint32_t lo = Next(fuzz_state);
				q32 = (uint64_t {hi} << 32u) | lo;
			}
			uint64_t q80 = 0;
			if ((Next(fuzz_state) & 1u) != 0) {
				const uint32_t hi = Next(fuzz_state);
				const uint32_t lo = Next(fuzz_state);
				q80 = (uint64_t {hi} << 32u) | lo;
			}
			const uint32_t bpre  = Next(fuzz_state) % 3u;
			const uint32_t bscan = Next(fuzz_state) % 4u;
			const int64_t  rel   = static_cast<int64_t>(Next(fuzz_state) % 8u) * 64 - 128;
			const int32_t  delta = (Next(fuzz_state) % 5u) == 0
			                           ? ((Next(fuzz_state) & 1u) != 0 ? 1 : -1)
			                           : 0;
			const bool     flip_predicted = (Next(fuzz_state) % 7u) == 0;
			const bool     flip_q32       = (Next(fuzz_state) % 11u) == 0;
			const uint32_t capacity = (Next(fuzz_state) % 3u) == 0 ? count / 2u : count;
			fuzz_mismatches += run_case(case_id++, a24, rel, count, q32, q80, bpre, bscan, delta,
			                            flip_predicted, flip_q32, capacity);
		}

		for (uint32_t ci = 0; ci < kDiffCountCount; ++ci) {
			std::printf("PREFIX-DIFF count %4u: cases=%u mismatches=%u\n", diff_counts[ci],
			            per_count_cases[ci], per_count_mismatches[ci]);
		}
		std::printf("PREFIX-DIFF overlap geometry: cases=%u mismatches=%u\n", overlap_cases, overlap_mismatches);
		std::printf("PREFIX-DIFF gates: cases=%u mismatches=%u\n", gate_cases, gate_mismatches);
		std::printf("PREFIX-DIFF fuzz: 200 cases mismatches=%u\n", fuzz_mismatches);
		std::printf("PREFIX-DIFF TOTAL: cases=%u mismatches=%u\n",
		            matrix_cases + overlap_cases + gate_cases + 200u,
		            matrix_mismatches + overlap_mismatches + gate_mismatches + fuzz_mismatches);
		Check(matrix_mismatches + overlap_mismatches + gate_mismatches + fuzz_mismatches == 0,
		      "PREFIX-DIFF: all differential cases match the reference oracle");
	}

	std::printf("native_backend_prefix_scan: %s (%d checks, %d failures)\n", g_failures == 0 ? "ok" : "FAILED",
	            g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_PREFIX_SCAN_TEST_MAIN
