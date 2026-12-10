#pragma once

// L3-C5 observed pass-template catalog (offline analysis of
// /mnt/hdd/anykyty-test/phase8-20261208/gameplay/input-0x70726f6768;
// full method + counts in docs/dev/experimental/l3/RENDER_GRAPH.md).
//
// These factories only DESCRIBE recurring sequences. A template becomes
// runnable natively only when the integrator also supplies per-op hooks
// (replacement recorders) and, where pinned, broker-template bindings —
// registration alone never executes anything. Shader hashes below are the
// breadcrumb sh0 values from that run (first 4 hex bytes shown in the doc
// are expanded here from the recorded 64-bit values).

#include "graphics/native_backend/renderGraph.h"

#include <cstdint>
#include <vector>

namespace Libs::Graphics::NativeBackend {

// Breadcrumb shader hashes (sh0) of the dominant recurring ops.
inline constexpr uint64_t kObservedShaderCompute7774 = 0x77740beff9e19676ull;
inline constexpr uint64_t kObservedShaderComputeAf4a = 0xaf4a688f1851a255ull;
inline constexpr uint64_t kObservedShaderCompute820a = 0x820a1ab8545fe0ccull;
inline constexpr uint64_t kObservedShaderDraw1a10    = 0x1a10d6433146efbaull;
inline constexpr uint64_t kObservedShaderIdxFba1     = 0xfba11d057157d7afull;
inline constexpr uint64_t kObservedShaderIdxF2f6     = 0xf2f6af20bb917844ull;
inline constexpr uint64_t kObservedShaderIdx86f7     = 0x86f7ddcb5cce2701ull;
inline constexpr uint64_t kObservedShaderDraw749d    = 0x749d74816bdb309eull;
inline constexpr uint64_t kObservedShaderComputeA2c2 = 0xa2c2ef490b824ac3ull;
inline constexpr uint64_t kObservedShaderCompute16fb = 0x16fb2540e1b92776ull;
inline constexpr uint64_t kObservedShaderCompute8a11 = 0x8a11f5045361ca4aull;
inline constexpr uint64_t kObservedShaderComputeA3a8 = 0xa3a89b8bcfd07b51ull;
// (49e1b519… mesh shader: only the 32-bit prefix was captured in the
// analysis summary; the full hash is intentionally not pinned here.)

namespace detail {

[[nodiscard]] inline PassTemplateStep ObservedStep(PassKind kind, uint64_t shader, const char* name,
                                                   uint32_t dim_x = 0, uint32_t dim_y = 0, uint32_t dim_z = 0,
                                                   uint32_t min_repeats = 1, uint32_t max_repeats = 1) {
	PassTemplateStep step;
	step.kind = kind;
	step.shader_hash = shader;
	step.name = name;
	if (dim_x != 0 || dim_y != 0 || dim_z != 0) {
		step.dim_mode = DimMatchMode::Exact;
		step.dim_x = dim_x;
		step.dim_y = dim_y;
		step.dim_z = dim_z;
	}
	step.min_repeats = min_repeats;
	step.max_repeats = max_repeats;
	return step;
}

} // namespace detail

// Compute triple: 7774 (5,5,33) -> af4a (32,1,1) -> 820a (32,1,1).
// Observed 372x as a whole tick, 364x as a submit segment; the 7-/9-op
// chained variants (pairs=3/4, 32x/49x) repeat (af4a,820a) after 7774.
[[nodiscard]] inline PassTemplate MakeComputeTripleTemplate(uint32_t pairs = 1) {
	PassTemplate tmpl;
	tmpl.name = pairs == 1 ? "compute-triple-7774-af4a-820a" : "compute-triple-chained";
	tmpl.observed_submit_segments = pairs == 1 ? 364 : (pairs == 3 ? 32 : (pairs == 4 ? 49 : 0));
	tmpl.steps.push_back(detail::ObservedStep(PassKind::Compute, kObservedShaderCompute7774, "7774", 5, 5, 33));
	for (uint32_t i = 0; i < pairs; ++i) {
		tmpl.steps.push_back(detail::ObservedStep(PassKind::Compute, kObservedShaderComputeAf4a, "af4a", 32, 1, 1));
		tmpl.steps.push_back(detail::ObservedStep(PassKind::Compute, kObservedShaderCompute820a, "820a", 32, 1, 1));
	}
	return tmpl;
}

// Indexed burst: fba1 repeated (observed run lengths 1,2,4,6,7 dominate;
// 30 indices each, flags 0x641), optionally one f2f6 (66 or 129 indices,
// so dim is NOT pinned) and optionally a trailing 1a10 draw. The exact
// one-step member fba1×1 occurred 200x as a tick; burst forms are the
// variable-length tail of the same family (see doc §2).
[[nodiscard]] inline PassTemplate MakeIndexedBurstTemplate(bool with_f2f6, bool with_trailing_draw) {
	PassTemplate tmpl;
	tmpl.name = "indexed-burst-fba1";
	tmpl.steps.push_back(detail::ObservedStep(PassKind::DrawIndexed, kObservedShaderIdxFba1, "fba1", 30, 0, 1, 1,
	                                          8));
	if (with_f2f6) {
		tmpl.steps.push_back(detail::ObservedStep(PassKind::DrawIndexed, kObservedShaderIdxF2f6, "f2f6"));
	}
	if (with_trailing_draw) {
		tmpl.steps.push_back(detail::ObservedStep(PassKind::Draw, kObservedShaderDraw1a10, "1a10"));
	}
	return tmpl;
}

[[nodiscard]] inline PassTemplate MakeSingleDrawTemplate() {
	PassTemplate tmpl;
	tmpl.name = "draw-single-1a10";
	tmpl.observed_submit_segments = 366;
	tmpl.steps.push_back(detail::ObservedStep(PassKind::Draw, kObservedShaderDraw1a10, "1a10"));
	return tmpl;
}

[[nodiscard]] inline PassTemplate MakeQuadDrawTemplate() {
	PassTemplate tmpl;
	tmpl.name = "draw-quad-749d-1a10-1a10";
	tmpl.observed_submit_segments = 52;
	tmpl.steps.push_back(detail::ObservedStep(PassKind::Draw, kObservedShaderDraw749d, "749d"));
	tmpl.steps.push_back(detail::ObservedStep(PassKind::Draw, kObservedShaderDraw1a10, "1a10", 0, 0, 0, 1, 2));
	return tmpl;
}

// Mesh pair: MeshDispatch is ALWAYS immediately followed by MeshReadback
// (51/51). Shader hash recorded from the run is only a 4-byte prefix in
// the analysis output (49e1b519…); the full 64-bit value must be filled
// by the integrator from a fresh capture before pinning shader_hash —
// hence shader_hash stays 0 (kind-only match) here.
[[nodiscard]] inline PassTemplate MakeMeshPairTemplate() {
	PassTemplate tmpl;
	tmpl.name = "mesh-dispatch-readback-pair";
	tmpl.observed_submit_segments = 51;
	tmpl.steps.push_back(detail::ObservedStep(PassKind::MeshDispatch, 0, "mesh-dispatch"));
	tmpl.steps.push_back(detail::ObservedStep(PassKind::MeshReadback, 0, "mesh-readback"));
	return tmpl;
}

// a2c2 burst: long same-shader compute runs (17 bursts; one 512-run in
// the sampled tail). Dims vary arbitrarily (1..64+) so dim stays Any.
// CAUTION: a2c2ef49… is the known 503,783-word overlay shader
// (SHADER_CATALOG_DESIGN.md); no native hook is proven for it. This
// template is a structural placeholder — without hooks every segment
// falls back to translated per-op execution (TemplateMismatch).
[[nodiscard]] inline PassTemplate MakeA2c2BurstTemplate() {
	PassTemplate tmpl;
	tmpl.name = "compute-burst-a2c2";
	tmpl.steps.push_back(
	    detail::ObservedStep(PassKind::Compute, kObservedShaderComputeA2c2, "a2c2", 0, 0, 0, 2, 0xFFFFFFFFu));
	return tmpl;
}

// L3 subsystem single-op templates. NOT observed in this gameplay run
// (817d: 0, dfb6/af6e: 0 — the run's sampled windows are dominated by the
// load/compile-progress scene); included because C1/C2/C3 hooks already
// exist (prefixScan.h kPrefixScanGuestShaderHash, argsGen.h
// kArgsGenGuestFinalizerHash) and the graph is their parent structure.
[[nodiscard]] inline PassTemplate MakePrefixScanTemplate() {
	PassTemplate tmpl;
	tmpl.name = "prefix-scan-817d";
	tmpl.steps.push_back(detail::ObservedStep(PassKind::PrefixScan, 0x817d9d2f8e73938dull, "817d"));
	return tmpl;
}

[[nodiscard]] inline PassTemplate MakeIndirectArgsTemplate() {
	PassTemplate tmpl;
	tmpl.name = "indirect-args-finalizer-d812";
	tmpl.steps.push_back(detail::ObservedStep(PassKind::IndirectArgs, 0xd812658aaf373e60ull, "d812"));
	return tmpl;
}

// All catalog templates above (unpinned l3 single-ops included). Order
// matters: longest/most-specific first so the chained triple beats the
// plain triple on 7-/9-op segments.
inline void RegisterObservedTemplates(RenderGraph& graph) {
	graph.RegisterTemplate(MakeComputeTripleTemplate(4));
	graph.RegisterTemplate(MakeComputeTripleTemplate(3));
	graph.RegisterTemplate(MakeComputeTripleTemplate(1));
	graph.RegisterTemplate(MakeIndexedBurstTemplate(true, true));
	graph.RegisterTemplate(MakeIndexedBurstTemplate(true, false));
	graph.RegisterTemplate(MakeIndexedBurstTemplate(false, true));
	graph.RegisterTemplate(MakeIndexedBurstTemplate(false, false));
	graph.RegisterTemplate(MakeSingleDrawTemplate());
	graph.RegisterTemplate(MakeQuadDrawTemplate());
	graph.RegisterTemplate(MakeMeshPairTemplate());
	graph.RegisterTemplate(MakeA2c2BurstTemplate());
	graph.RegisterTemplate(MakePrefixScanTemplate());
	graph.RegisterTemplate(MakeIndirectArgsTemplate());
}

} // namespace Libs::Graphics::NativeBackend
