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

	std::printf("native_backend_prefix_scan: %s (%d checks, %d failures)\n", g_failures == 0 ? "ok" : "FAILED",
	            g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_PREFIX_SCAN_TEST_MAIN
