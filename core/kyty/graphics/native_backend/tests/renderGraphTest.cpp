// Host-only regression test for the native_backend_render_graph native module (GPU-free, no
// Vulkan device; fake VkBuffer handles / dispatch as in the original
// offline differential test this file was ported from in-tree).
// Guarded by NATIVE_BACKEND_RENDER_GRAPH_TEST_MAIN: core/kyty/CMakeLists.txt globs graphics/**/*.cpp
// into kyty_gpu, so without the guard this TU would add a main() there.
// The standalone tests/CMakeLists.txt defines the macro for this target.

#ifdef NATIVE_BACKEND_RENDER_GRAPH_TEST_MAIN

#include "graphics/native_backend/renderGraph.h"
#include "graphics/native_backend/renderGraphPasses.h"
#include "graphics/native_backend/resourceBroker/resourceBroker.h"

#include <cstdio>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

using namespace Libs::Graphics::NativeBackend;

namespace {
int failures = 0;
void Check(bool cond, const char* what) {
	std::printf("%s %s\n", cond ? "PASS" : "FAIL", what);
	if (!cond) failures++;
}

struct FakeStore : IResourceBackingStore {
	std::unordered_map<uint64_t, BackingResourceInfo> infos;
	std::optional<BackingResourceInfo> QueryResource(uint64_t id) const override {
		auto it = infos.find(id);
		if (it == infos.end()) return std::nullopt;
		return it->second;
	}
};

int hook_calls = 0;
bool HookOk(void* ctx, const PassNode&) {
	(*static_cast<int*>(ctx))++;
	hook_calls++;
	return true;
}
bool HookFailSecond(void* ctx, const PassNode&) {
	int& n = *static_cast<int*>(ctx);
	return ++n < 2;
}

// Section 11 (BROKER-S4 release failure): the hook runs after the graph has
// Acquire()d the node's tokens and before release_held() Release()s them.
// Invalidating the node's own backing here drops those tokens (generation
// bumped), so the subsequent Release fails TokenNotActive. The hook itself
// returns true: the failure must be detected by release_held(), not by the
// hook-failure path.
struct ReleaseFailHookCtx {
	ResourceBroker* broker = nullptr;
	uint64_t        backing_id = 0;
	int             calls = 0;
	bool            invalidate_ok = false;
};
bool HookInvalidateOwnBacking(void* ctx_ptr, const PassNode&) {
	auto* ctx = static_cast<ReleaseFailHookCtx*>(ctx_ptr);
	ctx->calls++;
	ctx->invalidate_ok =
	    ctx->broker != nullptr && ctx->broker->InvalidateBackingResource(ctx->backing_id).ok;
	return true;
}

uint64_t Resolve(void*, const ResourceRange& r) { return r.guest_addr / 0x1000; }

ResourceRange Rng(uint64_t addr, uint64_t size, AccessMode a) {
	ResourceRange r;
	r.guest_addr = addr;
	r.size_bytes = size;
	r.access = a;
	return r;
}

PassNodeDesc Op(PassKind kind, uint64_t sh, uint32_t dx, uint32_t dy, uint32_t dz, void* hook_ctx,
                bool null_hook = false) {
	PassNodeDesc d;
	d.kind = kind;
	d.shader_hash = sh;
	d.dim_x = dx;
	d.dim_y = dy;
	d.dim_z = dz;
	d.hook = null_hook ? nullptr : &HookOk;
	d.hook_ctx = hook_ctx;
	return d;
}
} // namespace

int main() {
	FakeStore store;
	for (uint64_t i = 1; i < 64; ++i) {
		BackingResourceInfo info;
		info.backing_id = i;
		info.kind = ResourceKind::Buffer;
		info.size_bytes = 1 << 20;
		store.infos[i] = info;
	}
	ResourceBroker broker(store);

	// 1. Env off (override -1, env unset in this process by default): no-op.
	{
		RenderGraph g(&broker);
		int ctx = 0;
		auto d = Op(PassKind::Compute, kObservedShaderCompute7774, 5, 5, 33, &ctx);
		Check(!g.enabled(), "env-off by default");
		Check(!g.NoteOp(d).valid(), "env-off NoteOp invalid");
		Check(g.pending_op_count() == 0, "env-off stores nothing");
	}

	RenderGraph g(&broker);
	g.SetEnabledOverride(1);
	g.SetResourceResolver(&Resolve, nullptr);
	RegisterObservedTemplates(g);
	int ctx = 0;

	// 2. Exact triple with resolving ranges -> native.
	{
		hook_calls = 0;
		g.BeginTick(100, 1);
		ResourceRange in = Rng(0x10000, 0x4000, AccessMode::Read);
		ResourceRange out = Rng(0x20000, 0x4000, AccessMode::Write);
		static const ResourceRange ins[1] = {in};
		static const ResourceRange outs[1] = {out};
		auto mk = [&](PassKind k, uint64_t sh, uint32_t x, uint32_t y, uint32_t z) {
			auto d = Op(k, sh, x, y, z, &ctx);
			d.inputs = ins;
			d.outputs = outs;
			return d;
		};
		g.NoteOp(mk(PassKind::Compute, kObservedShaderCompute7774, 5, 5, 33));
		g.NoteOp(mk(PassKind::Compute, kObservedShaderComputeAf4a, 32, 1, 1));
		g.NoteOp(mk(PassKind::Compute, kObservedShaderCompute820a, 32, 1, 1));
		g.NoteSubmitBoundary(500);
		FrameResult fr = g.EndTick(1);
		Check(fr.segments.size() == 1 && fr.segments[0].decision == SegmentDecision::NativeExecuted,
		      "triple native");
		Check(fr.native_dispatches == 3 && fr.native_segments == 1 && fr.translated_segments == 0,
		      "triple frame counts");
		Check(hook_calls == 3, "triple hooks ran");
		auto snap = g.Snapshot();
		Check(snap.passes_native == 3 && snap.passes_translated == 0, "triple counters");
		std::printf("  %s\n", FormatRenderGraphCounters(snap).c_str());
	}

	// 3. Dim mismatch -> translated.
	{
		g.BeginTick(101, 2);
		g.NoteOp(Op(PassKind::Compute, kObservedShaderCompute7774, 9, 9, 1, &ctx));
		g.NoteOp(Op(PassKind::Compute, kObservedShaderComputeAf4a, 32, 1, 1, &ctx));
		g.NoteOp(Op(PassKind::Compute, kObservedShaderCompute820a, 32, 1, 1, &ctx));
		g.NoteSubmitBoundary(501);
		FrameResult fr = g.EndTick(2);
		Check(fr.segments[0].decision == SegmentDecision::NoTemplateMatch && fr.translated_segments == 1,
		      "dim mismatch translated");
	}

	// 4. Missing hook -> TemplateMismatch, translated, no execution.
	{
		hook_calls = 0;
		g.BeginTick(102, 3);
		auto d = Op(PassKind::Draw, kObservedShaderDraw1a10, 3, 0, 1, &ctx, true);
		g.NoteOp(d);
		g.NoteSubmitBoundary(502);
		FrameResult fr = g.EndTick(3);
		Check(fr.segments[0].decision == SegmentDecision::TemplateMismatch && hook_calls == 0,
		      "missing hook fallback");
	}

	// 5. Hook fails on 2nd op of triple -> NativeHookFailed, 1 native + 2 translated.
	{
		int fail_ctx = 0;
		g.BeginTick(103, 4);
		auto a = Op(PassKind::Compute, kObservedShaderCompute7774, 5, 5, 33, &fail_ctx);
		a.hook = &HookFailSecond;
		auto b = Op(PassKind::Compute, kObservedShaderComputeAf4a, 32, 1, 1, &fail_ctx);
		b.hook = &HookFailSecond;
		auto c = Op(PassKind::Compute, kObservedShaderCompute820a, 32, 1, 1, &fail_ctx);
		c.hook = &HookFailSecond;
		g.NoteOp(a);
		g.NoteOp(b);
		g.NoteOp(c);
		g.NoteSubmitBoundary(503);
		FrameResult fr = g.EndTick(4);
		Check(fr.segments[0].decision == SegmentDecision::NativeHookFailed && fr.segments[0].native_ops == 1,
		      "hook failure partial accounting");
	}

	// 6. Indexed burst fba1 x3 + f2f6 + 1a10 -> native (repeat matcher).
	{
		hook_calls = 0;
		g.BeginTick(104, 5);
		for (int i = 0; i < 3; ++i) g.NoteOp(Op(PassKind::DrawIndexed, kObservedShaderIdxFba1, 30, 0, 1, &ctx));
		g.NoteOp(Op(PassKind::DrawIndexed, kObservedShaderIdxF2f6, 129, 0, 1, &ctx));
		g.NoteOp(Op(PassKind::Draw, kObservedShaderDraw1a10, 3, 0, 1, &ctx));
		g.NoteSubmitBoundary(504);
		FrameResult fr = g.EndTick(5);
		Check(fr.segments[0].decision == SegmentDecision::NativeExecuted && fr.native_draws == 5,
		      "indexed burst native");
	}

	// 7. Shadow mode: matched but not executed.
	{
		hook_calls = 0;
		g.SetNativeReplayEnabled(false);
		g.BeginTick(105, 6);
		g.NoteOp(Op(PassKind::Draw, kObservedShaderDraw1a10, 3, 0, 1, &ctx));
		g.NoteSubmitBoundary(505);
		FrameResult fr = g.EndTick(6);
		Check(fr.segments[0].decision == SegmentDecision::RecordingOnly && hook_calls == 0, "shadow recording-only");
		g.SetNativeReplayEnabled(true);
	}

	// 8. Broker-template validation path (named binding must pin the live handle).
	{
		// Intended flow: graph attaches on first use, integrator reads the
		// handle back via CachedHandle(), pins it into a broker template,
		// and that template validates against the live broker afterwards.
		RenderGraph g3(&broker);
		g3.SetEnabledOverride(1);
		g3.SetResourceResolver(&Resolve, nullptr);
		g3.RegisterTemplate(MakeSingleDrawTemplate());
		ResourceRange named = Rng(0x30000, 0x1000, AccessMode::Read); // backing 0x30 via resolver
		named.name = "src";
		static const ResourceRange named_in[1] = {named};
		hook_calls = 0;
		g3.BeginTick(106, 7);
		auto d0 = Op(PassKind::Draw, kObservedShaderDraw1a10, 3, 0, 1, &ctx);
		d0.inputs = named_in;
		g3.NoteOp(d0);
		g3.NoteSubmitBoundary(506);
		FrameResult fr0 = g3.EndTick(7);
		Check(fr0.segments[0].decision == SegmentDecision::NativeExecuted, "broker-template priming run native");
		const auto cached = g3.CachedHandle(0x30);
		Check(cached.has_value() && cached->valid(), "cached handle readable");
		PassTemplate tmpl;
		tmpl.name = "test-broker-template";
		PassTemplateStep step;
		step.kind = PassKind::Draw;
		step.shader_hash = kObservedShaderDraw1a10;
		step.name = "1a10";
		step.pin_first_input = true;
		step.pin_input_addr = 0x30000;
		step.pin_input_size = 0x1000;
		tmpl.steps.push_back(step);
		CommandTemplate ct;
		ct.template_version = 1;
		BindingRequirement req;
		req.name = "src";
		req.expected_handle = *cached;
		req.access = AccessMode::Read;
		req.required_owner = BackendOwner::Unowned;
		ct.bindings.push_back(req);
		tmpl.broker_template = ct;
		RenderGraph g4(&broker);
		g4.SetEnabledOverride(1);
		g4.SetResourceResolver(&Resolve, nullptr);
		g4.PrimeHandleCache(0x30, *cached);
		g4.RegisterTemplate(tmpl);
		hook_calls = 0;
		g4.BeginTick(107, 8);
		auto d = Op(PassKind::Draw, kObservedShaderDraw1a10, 3, 0, 1, &ctx);
		d.inputs = named_in;
		g4.NoteOp(d);
		g4.NoteSubmitBoundary(507);
		FrameResult fr = g4.EndTick(8);
		Check(fr.segments[0].decision == SegmentDecision::NativeExecuted && hook_calls == 1,
		      "broker template validated native");
		// Wrong guest range -> pin mismatch -> translated (no blind replay).
		g4.BeginTick(108, 9);
		ResourceRange wrong = Rng(0x31000, 0x1000, AccessMode::Read);
		wrong.name = "src";
		static const ResourceRange wrong_in[1] = {wrong};
		auto dw = Op(PassKind::Draw, kObservedShaderDraw1a10, 3, 0, 1, &ctx);
		dw.inputs = wrong_in;
		g4.NoteOp(dw);
		g4.NoteSubmitBoundary(508);
		FrameResult frw = g4.EndTick(9);
		Check(frw.segments[0].decision == SegmentDecision::NoTemplateMatch, "range pin mismatch translated");
	}

	// 9. Recorder seam: second registration rejected; Notify reaches graph 2.
	{
		RenderGraph g2(&broker);
		g2.SetEnabledOverride(1);
		g2.RegisterTemplate(MakeSingleDrawTemplate());
		Check(RegisterRenderGraphRecorderSeam(MakeRenderGraphRecorderSeam(&g2)), "seam first registration");
		Check(!RegisterRenderGraphRecorderSeam(MakeRenderGraphRecorderSeam(&g2)), "seam duplicate rejected");
		Check(RenderGraphSeamRegistered(), "seam registered");
		NotifyRenderGraphTickBegin(200, 9);
		auto d = Op(PassKind::Draw, kObservedShaderDraw1a10, 3, 0, 1, &ctx);
		NotifyRenderGraphOp(d);
		NotifyRenderGraphSubmit(200, 900);
		FrameResult fr = g2.EndTick(9);
		Check(fr.segments.size() == 1 && fr.segments[0].decision == SegmentDecision::NativeExecuted,
		      "seam-fed native");
	}

	// 9b. StepKey / TemplateFingerprint exactness.
	{
		auto d = Op(PassKind::DrawIndexed, 0x1234, 30, 0, 1, &ctx);
		d.guest_shader_addr = 0x70726f6768ull;
		d.guest_shader2_addr = 0x99ull;
		d.flags = 0x641;
		d.vertex_count = 10;
		d.index_count = 30;
		d.instance_count = 2;
		PassNode node;
		node.kind = d.kind; node.shader_hash = d.shader_hash;
		node.guest_shader_addr = d.guest_shader_addr; node.guest_shader2_addr = d.guest_shader2_addr;
		node.flags = d.flags; node.dim_x = d.dim_x; node.dim_y = d.dim_y; node.dim_z = d.dim_z;
		node.vertex_count = d.vertex_count; node.index_count = d.index_count;
		node.instance_count = d.instance_count;
		const StepKey from_desc = StepKeyOf(d);
		const StepKey from_node = StepKeyOf(node);
		Check(from_desc == from_node, "stepkey desc/node agree");
		Check(from_desc.kind == PassKind::DrawIndexed && from_desc.guest_shader_addr == 0x70726f6768ull &&
		          from_desc.instance_count == 2,
		      "stepkey fields copied");
		const StepKey seq1[1] = {from_desc};
		Check(TemplateFingerprint(seq1) == TemplateFingerprint(seq1), "fingerprint deterministic");
		Check(TemplateFingerprint({}) != TemplateFingerprint(seq1), "fingerprint empty != one step");
		const StepKey seq2[2] = {from_desc, from_desc};
		Check(TemplateFingerprint(seq2) != TemplateFingerprint(seq1), "fingerprint length-sensitive");
		// Every identity field must perturb the fingerprint.
		auto differs = [&](StepKey k, const char* what) {
			std::vector<StepKey> base{from_desc}, tweaked{k};
			Check(TemplateFingerprint(base) != TemplateFingerprint(tweaked), what);
		};
		{ StepKey k = from_desc; k.kind = PassKind::Draw; differs(k, "fingerprint kind-sensitive"); }
		{ StepKey k = from_desc; k.shader_hash ^= 1; differs(k, "fingerprint shader-sensitive"); }
		{ StepKey k = from_desc; k.guest_shader_addr ^= 1; differs(k, "fingerprint guest-addr-sensitive"); }
		{ StepKey k = from_desc; k.guest_shader2_addr ^= 1; differs(k, "fingerprint guest2-sensitive"); }
		{ StepKey k = from_desc; k.flags ^= 1; differs(k, "fingerprint flags-sensitive"); }
		{ StepKey k = from_desc; k.dim_x ^= 1; differs(k, "fingerprint dimx-sensitive"); }
		{ StepKey k = from_desc; k.dim_y ^= 1; differs(k, "fingerprint dimy-sensitive"); }
		{ StepKey k = from_desc; k.dim_z ^= 1; differs(k, "fingerprint dimz-sensitive"); }
		{ StepKey k = from_desc; k.vertex_count ^= 1; differs(k, "fingerprint vert-sensitive"); }
		{ StepKey k = from_desc; k.index_count ^= 1; differs(k, "fingerprint idx-sensitive"); }
		{ StepKey k = from_desc; k.instance_count ^= 1; differs(k, "fingerprint inst-sensitive"); }
		// Order matters.
		StepKey other = from_desc;
		other.kind = PassKind::Compute;
		other.shader_hash = 42;
		const StepKey ab[2] = {from_desc, other};
		const StepKey ba[2] = {other, from_desc};
		Check(TemplateFingerprint(ab) != TemplateFingerprint(ba), "fingerprint order-sensitive");
	}
	// 9c. MatchNodes structural matcher (catalog hit without tick state).
	{
		RenderGraph gm;
		gm.SetEnabledOverride(1);
		gm.RegisterTemplate(MakeSingleDrawTemplate());
		PassNode hit;
		hit.kind = PassKind::Draw;
		hit.shader_hash = kObservedShaderDraw1a10;
		PassNode miss = hit;
		miss.shader_hash = 0xbeef;
		uint64_t matched_id = 0;
		const PassNode hit_span[1] = {hit};
		Check(gm.MatchNodes(hit_span, &matched_id) && matched_id != 0, "matchnodes hit sets id");
		matched_id = 0;
		const PassNode miss_span[1] = {miss};
		Check(!gm.MatchNodes(miss_span, &matched_id), "matchnodes miss on shader mismatch");
		Check(!gm.MatchNodes({}, &matched_id), "matchnodes miss on empty");
	}
	// 9d. Production recorder: observed ring, repeat, lookup, counters, stub replay.
	{
		// Disabled graph: nothing counted, outcome Disabled.
		RenderGraph off_graph;
		off_graph.SetEnabledOverride(0);
		RenderGraphRecorder off_rec(&off_graph);
		auto d0 = Op(PassKind::Compute, 0xaaa1, 32, 1, 1, &ctx);
		const PassNodeDesc one[1] = {d0};
		Check(off_rec.RecordSubmit(one, 1, 10).outcome == RecordOutcome::Disabled, "recorder disabled graph");
		Check(off_rec.Snapshot().submitted == 0, "recorder disabled counts nothing");
		// Null graph + env unset (this process): also disabled. (Env-dependent
		// like section 1; ctest runs with the env unset.)
		RenderGraphRecorder null_rec;
		Check(null_rec.RecordSubmit(one, 1, 10).outcome == RecordOutcome::Disabled, "recorder null graph env-off");

		RenderGraph on_graph;
		on_graph.SetEnabledOverride(1); // no catalog: observed-ring only
		RenderGraphRecorder rec(&on_graph);
		const RecordResult first = rec.RecordSubmit(one, 5, 100);
		Check(first.outcome == RecordOutcome::NewObserved && first.observed_id == 1 && first.step_count == 1 &&
		          first.catalog_template_id == 0 && first.fingerprint != 0,
		      "recorder first sight new-observed");
		const RecordResult repeat = rec.RecordSubmit(one, 6, 101);
		Check(repeat.outcome == RecordOutcome::ObservedRepeat && repeat.observed_id == 1 &&
		          repeat.fingerprint == first.fingerprint,
		      "recorder exact repeat observed");
		// Different dims -> different fingerprint -> new template.
		auto d1 = d0;
		d1.dim_x = 33;
		const PassNodeDesc tweaked[1] = {d1};
		const RecordResult second = rec.RecordSubmit(tweaked, 7, 102);
		Check(second.outcome == RecordOutcome::NewObserved && second.observed_id == 2 &&
		          second.fingerprint != first.fingerprint,
		      "recorder dim change is new template");
		const auto looked = rec.LookupObserved(first.fingerprint);
		Check(looked.has_value() && looked->observed_id == 1 && looked->observed_count == 2 &&
		          looked->first_submit_serial == 100 && looked->last_submit_serial == 101 &&
		          looked->first_tick == 5 && looked->last_tick == 6 && looked->steps.size() == 1 &&
		          !looked->steps_truncated && looked->steps[0] == StepKeyOf(d0),
		      "recorder LookupObserved entry (count after repeat)");
		Check(!rec.LookupObserved(0xdeadbeefull).has_value(), "recorder lookup miss");
		Check(rec.observed_template_count() == 2, "recorder ring count");
		// Empty segment: submitted only.
		Check(rec.RecordSubmit({}, 8, 103).outcome == RecordOutcome::Empty, "recorder empty segment");
		{
			const auto snap = rec.Snapshot();
			Check(snap.submitted == 4 && snap.recorded_segments == 3 && snap.recorded_ops == 3 &&
			          snap.matched == 1 && snap.mismatched == 2 && snap.catalog_matched == 0 &&
			          snap.new_templates == 2 && snap.dropped == 0 && snap.suppressed == 0,
			      "recorder counters (record+log only, suppressed stays 0)");
		}
		// Oversized segment: TooLarge + dropped, never stored.
		{
			std::vector<PassNodeDesc> huge(RenderGraphRecorder::kMaxOpsPerSegment + 1, d0);
			const RecordResult big = rec.RecordSubmit(huge, 9, 104);
			Check(big.outcome == RecordOutcome::TooLarge && rec.Snapshot().dropped == 1 &&
			          rec.observed_template_count() == 2,
			      "recorder oversized dropped");
		}
		// Overflow ops param folds into counters.
		{
			const RecordResult r = rec.RecordSubmit(one, 10, 105, 7);
			Check(r.outcome == RecordOutcome::PinnedCatalogHit && r.pinned_template_id == 1 && rec.Snapshot().overflow_ops == 7 && rec.Snapshot().pinned_matched == 1 && rec.Snapshot().catalog_matched == 1 && rec.pinned_template_count() == 1, // RG-ACT
			      "recorder overflow_ops folded");
		}
		// Catalog hit path: graph with the single-draw catalog template.
		{
			RenderGraph cat_graph;
			cat_graph.SetEnabledOverride(1);
			cat_graph.RegisterTemplate(MakeSingleDrawTemplate());
			RenderGraphRecorder cat_rec(&cat_graph);
			auto dd = Op(PassKind::Draw, kObservedShaderDraw1a10, 3, 0, 1, &ctx);
			const PassNodeDesc draw_ops[1] = {dd};
			const RecordResult hit = cat_rec.RecordSubmit(draw_ops, 11, 200);
			Check(hit.outcome == RecordOutcome::CatalogHit && hit.catalog_template_id != 0,
			      "recorder catalog hit");
			Check(cat_rec.Snapshot().catalog_matched == 1 && cat_rec.Snapshot().matched == 1,
			      "recorder catalog counters");
		}
		// Replay stub: no env / no hook -> false; never suppresses.
		{
			RenderGraphReplayRequest req{};
			req.fingerprint = first.fingerprint;
			const StepKey step = StepKeyOf(d0);
			const StepKey steps[1] = {step};
			req.steps = steps;
			Check(!rec.TryReplaySegment(req), "replay stub false without env/hook");
			Check(rec.Snapshot().suppressed == 0, "replay stub never suppresses");
			Check(!RenderGraphReplayEnabledFromEnv(), "replay env off by default");
		}
		Check(std::string(ToString(RecordOutcome::ObservedRepeat)) == "observed-repeat", "outcome name");
	}

	// 10. Env helper.
	Check(!RenderGraphEnvValueEnabled(nullptr) && !RenderGraphEnvValueEnabled("") &&
	          !RenderGraphEnvValueEnabled("0") && RenderGraphEnvValueEnabled("1"),
	      "env value rule");

	// 11. BROKER-S4 release failure: hook invalidates its own backing between
	// Acquire and Release -> Release TokenNotActive -> the segment aborts as
	// BrokerRejected and the failed op is NOT counted native. Fresh
	// store/broker/graph so the counter assertions below are absolute.
	// No stderr-log assertion: this harness has no stderr capture (Check is
	// printf-only), so the throttled "[render-graph] release-failed" line
	// simply appears on stderr in standalone output.
	{
		FakeStore rel_store;
		BackingResourceInfo rel_info;
		rel_info.backing_id = 0x61;
		rel_info.kind = ResourceKind::Buffer;
		rel_info.size_bytes = 1 << 20;
		rel_store.infos[0x61] = rel_info;
		ResourceBroker rel_broker(rel_store);
		RenderGraph rel_graph(&rel_broker);
		rel_graph.SetEnabledOverride(1);
		rel_graph.SetResourceResolver(&Resolve, nullptr);
		rel_graph.RegisterTemplate(MakeSingleDrawTemplate());

		ReleaseFailHookCtx rel_ctx;
		rel_ctx.broker = &rel_broker;
		rel_ctx.backing_id = 0x61;
		ResourceRange in = Rng(0x61000, 0x1000, AccessMode::Read); // backing 0x61 via resolver
		static const ResourceRange rel_ins[1] = {in};
		auto d = Op(PassKind::Draw, kObservedShaderDraw1a10, 3, 0, 1, &rel_ctx);
		d.hook = &HookInvalidateOwnBacking;
		d.inputs = rel_ins;

		rel_graph.BeginTick(109, 10);
		rel_graph.NoteOp(d);
		rel_graph.NoteSubmitBoundary(600);
		FrameResult fr = rel_graph.EndTick(10);

		Check(rel_ctx.calls == 1 && rel_ctx.invalidate_ok,
		      "release-fail hook ran and invalidated backing");
		Check(fr.segments.size() == 1 && fr.segments[0].decision == SegmentDecision::BrokerRejected,
		      "release failure aborts as BrokerRejected");
		Check(fr.segments.size() == 1 && fr.segments[0].native_ops == 0,
		      "release failure does not count failed op native");
		Check(fr.native_segments == 0 && fr.translated_segments == 1,
		      "release failure frame segment counts");
		const auto rel_snap = rel_graph.Snapshot();
		Check(rel_snap.passes_native == 0, "release failure passes_native == 0");
		Check(rel_snap.hooks_failed == 0 && rel_snap.broker_acquire_failures == 0,
		      "release failure is neither hook nor acquire failure");
		Check(rel_snap.templates_validation_failed == 1, "release failure validation-failed count");
		// Fixed (RGTICK-FIX): BrokerRejected at op 0 with native_ops == 0
		// must count translated exactly once. The failed-execute branch
		// counts every op translated (done == 0) and marks the ops counted,
		// so the BrokerRejected/native_ops==0 post-branch no longer recounts
		// them; this 1-op segment yields passes_translated=1 (and
		// translated_by_kind[Draw]=1).
		Check(rel_snap.passes_translated == 1,
		      "BrokerRejected-at-op0 passes_translated == 1 for 1 op");
		Check(rel_snap.translated_by_kind[static_cast<size_t>(PassKind::Draw)] == 1,
		      "translated_by_kind[Draw] == 1 for 1 op");
	}

	auto snap = g.Snapshot();
	std::printf("final: %s\n", FormatRenderGraphCounters(snap).c_str());
	Check(snap.passes_native > 0 && snap.passes_translated > 0, "counters both paths");
	std::printf(failures == 0 ? "ALL PASS\n" : "%d FAILURES\n", failures);
	return failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_RENDER_GRAPH_TEST_MAIN
