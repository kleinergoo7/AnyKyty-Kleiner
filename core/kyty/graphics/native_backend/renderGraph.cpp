#include "graphics/native_backend/renderGraph.h"

#include "graphics/native_backend/resourceBroker/resourceBroker.h"

#include <cstdio>
#include <cstdlib>
#include <utility>

namespace Libs::Graphics::NativeBackend {
namespace {

bool StepMatchesNode(const PassTemplateStep& step, const PassNode& node) noexcept {
	if (step.kind != PassKind::Unknown && step.kind != node.kind) return false;
	if (step.shader_hash != 0 && step.shader_hash != node.shader_hash) return false;
	if (step.pin_flags && ((node.flags & step.flags_mask) != (step.flags & step.flags_mask))) return false;
	if (step.dim_mode == DimMatchMode::Exact &&
	    (node.dim_x != step.dim_x || node.dim_y != step.dim_y || node.dim_z != step.dim_z)) {
		return false;
	}
	if (step.pin_first_input) {
		if (node.inputs.empty() || node.inputs[0].guest_addr != step.pin_input_addr ||
		    node.inputs[0].size_bytes != step.pin_input_size) {
			return false;
		}
	}
	return true;
}

// Recursive matcher with backtracking over repeat ranges. Adjacent steps
// differ in (kind, shader_hash) by RegisterTemplate contract, so the
// search is near-linear in practice; segments are submit-sized.
bool MatchFrom(const std::vector<PassTemplateStep>& steps, size_t step_index,
               const std::vector<PassNode>& nodes, size_t node_index) noexcept {
	if (step_index == steps.size()) return node_index == nodes.size();
	const PassTemplateStep& step = steps[step_index];
	uint32_t max_here = step.max_repeats;
	const uint32_t remaining = static_cast<uint32_t>(nodes.size() - node_index);
	if (max_here > remaining) max_here = remaining;
	// Try the longest run first (bursts), backtrack to shorter runs.
	for (uint32_t count = max_here;; --count) {
		if (count >= step.min_repeats) {
			bool ok = true;
			for (uint32_t i = 0; i < count; ++i) {
				if (!StepMatchesNode(step, nodes[node_index + i])) {
					ok = false;
					break;
				}
			}
			if (ok && MatchFrom(steps, step_index + 1, nodes, node_index + count)) return true;
		}
		if (count == step.min_repeats || count == 0) break;
	}
	return false;
}

void CountKind(std::atomic<uint64_t>* by_kind, PassKind kind) noexcept {
	if (static_cast<size_t>(kind) < kPassKindCount) by_kind[static_cast<size_t>(kind)]++;
}

} // namespace

bool RenderGraphEnvValueEnabled(const char* value) noexcept {
	if (value == nullptr || value[0] == '\0') return false;
	return !(value[0] == '0' && value[1] == '\0');
}

bool RenderGraphEnabledFromEnv() noexcept {
	return RenderGraphEnvValueEnabled(std::getenv("KYTY_NATIVE_BACKEND_RENDER_GRAPH")) ||
	       RenderGraphEnvValueEnabled(std::getenv("KYTY_RAGE_NATIVE_RENDER_GRAPH"));
}

std::string FormatRenderGraphCounters(const RenderGraphCounters& c) {
	char buf[640];
	std::snprintf(buf, sizeof(buf),
	              "[kyty-render-graph] win=%llu win_native=%llu seg=%llu seg_native=%llu "
	              "pass_native=%llu pass_translated=%llu native_pct=%.1f%% tmpl_match=%llu "
	              "tmpl_invalid=%llu hooks_missing=%llu hooks_failed=%llu broker_attach_fail=%llu "
	              "broker_acquire_fail=%llu ranges_unresolved=%llu submits=%llu",
	              static_cast<unsigned long long>(c.windows_total),
	              static_cast<unsigned long long>(c.windows_native),
	              static_cast<unsigned long long>(c.segments_total),
	              static_cast<unsigned long long>(c.segments_native),
	              static_cast<unsigned long long>(c.passes_native),
	              static_cast<unsigned long long>(c.passes_translated), c.native_pass_pct(),
	              static_cast<unsigned long long>(c.templates_matched),
	              static_cast<unsigned long long>(c.templates_validation_failed),
	              static_cast<unsigned long long>(c.hooks_missing),
	              static_cast<unsigned long long>(c.hooks_failed),
	              static_cast<unsigned long long>(c.broker_attach_failures),
	              static_cast<unsigned long long>(c.broker_acquire_failures),
	              static_cast<unsigned long long>(c.ranges_unresolved),
	              static_cast<unsigned long long>(c.submit_boundaries));
	return buf;
}

RenderGraph::RenderGraph(ResourceBroker* broker) : broker_(broker) {}

bool RenderGraph::enabled() const noexcept {
	if (enabled_override_ == 0) return false;
	if (enabled_override_ > 0) return true;
	return RenderGraphEnabledFromEnv();
}

void RenderGraph::RegisterTemplate(PassTemplate tmpl) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (tmpl.id == 0) {
		uint64_t next = 1;
		for (const PassTemplate& existing : templates_) {
			if (existing.id >= next) next = existing.id + 1;
		}
		tmpl.id = next;
	}
	templates_.push_back(std::move(tmpl));
}

std::optional<ResourceHandle> RenderGraph::CachedHandle(uint64_t backing_id) const {
	std::lock_guard<std::mutex> lock(mutex_);
	const auto it = handle_cache_.find(backing_id);
	if (it == handle_cache_.end()) return std::nullopt;
	return it->second;
}

void RenderGraph::PrimeHandleCache(uint64_t backing_id, ResourceHandle handle) {
	std::lock_guard<std::mutex> lock(mutex_);
	handle_cache_[backing_id] = handle;
}

void RenderGraph::BeginTick(uint64_t tick, uint64_t flip_serial) {
	if (!enabled()) return;
	std::lock_guard<std::mutex> lock(mutex_);
	current_tick_ = tick;
	current_flip_ = flip_serial;
	// A half-open previous tick is the caller's error (EndTick must close
	// it); its segments stay pending until EndTick decides them.
}

PassId RenderGraph::NoteOp(const PassNodeDesc& desc) {
	if (!enabled()) return PassId{};
	std::lock_guard<std::mutex> lock(mutex_);
	if (segments_.empty() || segments_.back().closed) segments_.push_back(Segment{});
	PassNode node;
	node.id.value = next_pass_id_++;
	node.kind = desc.kind;
	node.shader_hash = desc.shader_hash;
	node.guest_pc = desc.guest_pc;
	node.flags = desc.flags;
	node.dim_x = desc.dim_x;
	node.dim_y = desc.dim_y;
	node.dim_z = desc.dim_z;
	node.vertex_count = desc.vertex_count;
	node.index_count = desc.index_count;
	node.instance_count = desc.instance_count;
	node.tick = desc.tick != 0 ? desc.tick : current_tick_;
	node.flip_serial = desc.flip_serial != 0 ? desc.flip_serial : current_flip_;
	node.submit_serial = desc.submit_serial;
	node.inputs.assign(desc.inputs.begin(), desc.inputs.end());
	node.outputs.assign(desc.outputs.begin(), desc.outputs.end());
	node.hook = desc.hook;
	node.hook_ctx = desc.hook_ctx;
	node.tag.assign(desc.tag);
	const PassId id = node.id;
	segments_.back().nodes.push_back(std::move(node));
	counters_.ops_recorded++;
	return id;
}

PassId RenderGraph::AddPass(PassNode node) {
	if (!enabled()) return PassId{};
	std::lock_guard<std::mutex> lock(mutex_);
	if (segments_.empty() || segments_.back().closed) segments_.push_back(Segment{});
	if (!node.id.valid()) node.id.value = next_pass_id_++;
	if (node.tick == 0) node.tick = current_tick_;
	if (node.flip_serial == 0) node.flip_serial = current_flip_;
	const PassId id = node.id;
	segments_.back().nodes.push_back(std::move(node));
	counters_.ops_recorded++;
	return id;
}

void RenderGraph::NoteSubmitBoundary(uint64_t submit_serial) {
	if (!enabled()) return;
	std::lock_guard<std::mutex> lock(mutex_);
	counters_.submit_boundaries++;
	if (segments_.empty()) {
		segments_.push_back(Segment{});
	}
	segments_.back().submit_serial = submit_serial;
	segments_.back().closed = true;
}

bool RenderGraph::MatchSegment(const Segment& segment, const PassTemplate*& matched) const {
	matched = nullptr;
	if (segment.nodes.empty()) return false;
	for (const PassTemplate& tmpl : templates_) {
		if (tmpl.steps.empty()) continue;
		if (MatchFrom(tmpl.steps, 0, segment.nodes, 0)) {
			matched = &tmpl;
			return true;
		}
	}
	return false;
}

bool RenderGraph::ResolveNodeHandles(PassNode& node, std::vector<ResourceHandle>& handles) {
	handles.clear();
	// Inputs then outputs, in declaration order.
	for (size_t pass = 0; pass < 2; ++pass) {
		std::vector<ResourceRange>& ranges = pass == 0 ? node.inputs : node.outputs;
		for (ResourceRange& range : ranges) {
			if (!range.valid()) {
				handles.push_back(ResourceHandle{});
				continue;
			}
			uint64_t backing_id = range.backing_id_hint;
			if (resolve_fn_ != nullptr) {
				if (const uint64_t resolved = resolve_fn_(resolve_ctx_, range); resolved != 0) {
					backing_id = resolved;
				}
			}
			if (backing_id == 0 || broker_ == nullptr) {
				if (backing_id == 0) counters_.ranges_unresolved++;
				handles.push_back(ResourceHandle{});
				continue;
			}
			ResourceHandle handle;
			const auto cached = handle_cache_.find(backing_id);
			if (cached != handle_cache_.end() && cached->second.valid() &&
			    broker_->Lookup(cached->second).has_value()) {
				handle = cached->second;
			} else {
				auto attached = broker_->AttachResource(backing_id);
				if (!attached.ok) {
					// AlreadyAttached with a live overlay: recover via the
					// cached handle if Lookup confirms it; else reject.
					if (cached != handle_cache_.end() && cached->second.valid() &&
					    broker_->Lookup(cached->second).has_value()) {
						handle = cached->second;
					} else {
						counters_.broker_attach_failures++;
						return false;
					}
				} else {
					handle = attached.value;
					handle_cache_[backing_id] = handle;
				}
			}
			handles.push_back(handle);
		}
	}
	return true;
}

bool RenderGraph::ExecuteSegmentNative(Segment& segment, const PassTemplate& tmpl,
                                       const RenderGraphExecuteOptions& options, SegmentResult& result) {
	(void)tmpl;
	// Phase 1: resolve every node's handles (broker attach; cache only).
	std::vector<std::vector<ResourceHandle>> handles_per_node(segment.nodes.size());
	for (size_t i = 0; i < segment.nodes.size(); ++i) {
		if (!ResolveNodeHandles(segment.nodes[i], handles_per_node[i])) {
			result.decision = SegmentDecision::BrokerRejected;
			return false;
		}
	}
	// Phase 2: broker-template validation against the live broker.
	if (broker_ != nullptr && tmpl.broker_template.has_value()) {
		const CommandTemplate& expected = *tmpl.broker_template;
		std::vector<DynamicBinding> bindings;
		for (size_t i = 0; i < segment.nodes.size(); ++i) {
			const PassNode& node = segment.nodes[i];
			size_t handle_index = 0;
			auto push_range = [&](const ResourceRange& range, AccessMode access) mutable {
				// Only ranges named after a template requirement take part
				// in broker-template validation; unnamed ranges are still
				// acquired in phase 3 but are not template bindings.
				bool wanted = false;
				for (const BindingRequirement& req : expected.bindings) {
					if (req.name == range.name && !range.name.empty()) wanted = true;
				}
				if (wanted) {
					DynamicBinding binding;
					binding.name = range.name;
					if (handle_index < handles_per_node[i].size()) {
						binding.handle = handles_per_node[i][handle_index];
					}
					binding.offset = 0;
					binding.format_tag = range.format_tag;
					binding.access = access;
					bindings.push_back(std::move(binding));
				}
				++handle_index;
			};
			for (const ResourceRange& range : node.inputs) push_range(range, range.access);
			for (const ResourceRange& range : node.outputs) push_range(range, range.access);
		}
		const TemplateKey effective_key =
		    options.current_template_key != nullptr ? *options.current_template_key : expected.key;
		const ValidationResult validation = broker_->ValidateTemplate(expected, effective_key, bindings);
		if (!validation.valid()) {
			result.decision = SegmentDecision::BrokerRejected;
			return false;
		}
	}
	// Phase 3: per-node declare + acquire -> hook -> release, sequentially.
	// Sequential (not all-nodes-up-front) token holding is required: guest
	// passes routinely reuse the same buffer as op N's output and op N+1's
	// input, which the broker correctly rejects as DoubleOwnership if both
	// exclusive tokens were held at once. Phases 1-2 already proved every
	// hook exists and (when stamped) the broker template validates, so the
	// only late failures left are a mid-segment acquire rejection or a
	// hook returning false; both stop the segment with native_ops counting
	// exactly the ops that already ran (the rest fall back to translated).
	for (size_t i = 0; i < segment.nodes.size(); ++i) {
		PassNode& node = segment.nodes[i];
		std::vector<OwnershipToken> held;
		auto release_held = [&]() {
			if (broker_ == nullptr) return;
			for (auto it = held.rbegin(); it != held.rend(); ++it) (void)broker_->Release(*it);
			held.clear();
		};
		if (broker_ != nullptr) {
			std::vector<UsageDeclaration> declarations;
			size_t handle_index = 0;
			auto declare_range = [&](const ResourceRange& range) {
				if (handle_index < handles_per_node[i].size() && handles_per_node[i][handle_index].valid()) {
					UsageDeclaration decl;
					decl.handle = handles_per_node[i][handle_index];
					decl.access = range.access;
					decl.stage = range.stage;
					declarations.push_back(decl);
				}
				++handle_index;
			};
			for (const ResourceRange& range : node.inputs) declare_range(range);
			for (const ResourceRange& range : node.outputs) declare_range(range);
			if (!declarations.empty()) {
				if (auto status = broker_->DeclareUsage(node.id, declarations); !status.ok) {
					counters_.broker_acquire_failures++;
					result.decision = SegmentDecision::BrokerRejected;
					return false;
				}
			}
			handle_index = 0;
			bool ok = true;
			auto acquire_range = [&](const ResourceRange& range) {
				const ResourceHandle handle =
				    handle_index < handles_per_node[i].size() ? handles_per_node[i][handle_index] : ResourceHandle{};
				++handle_index;
				if (!handle.valid()) return; // unresolved range: nothing to own
				const BackendOwner owner =
				    HasWrite(range.access) ? BackendOwner::Native : BackendOwner::SharedRead;
				auto token = broker_->Acquire(node.id, handle, owner);
				if (!token.ok) {
					counters_.broker_acquire_failures++;
					ok = false;
					return;
				}
				held.push_back(token.value);
			};
			for (const ResourceRange& range : node.inputs) acquire_range(range);
			for (const ResourceRange& range : node.outputs) acquire_range(range);
			if (!ok) {
				release_held();
				(void)broker_->ClearPassUsage(node.id);
				result.decision = SegmentDecision::BrokerRejected;
				return false;
			}
		}
		if (!node.has_hook()) {
			release_held();
			if (broker_ != nullptr) (void)broker_->ClearPassUsage(node.id);
			counters_.hooks_missing++;
			result.decision = SegmentDecision::TemplateMismatch;
			return false;
		}
		if (!node.hook(node.hook_ctx, node)) {
			release_held();
			if (broker_ != nullptr) (void)broker_->ClearPassUsage(node.id);
			counters_.hooks_failed++;
			result.decision = SegmentDecision::NativeHookFailed;
			return false;
		}
		result.native_ops++;
		release_held();
		if (broker_ != nullptr) (void)broker_->ClearPassUsage(node.id);
	}
	if (broker_ != nullptr) (void)broker_->SignalTimeline();
	result.decision = SegmentDecision::NativeExecuted;
	return true;
}

FrameResult RenderGraph::EndTick(uint64_t flip_serial, const RenderGraphExecuteOptions& options) {
	FrameResult frame;
	if (!enabled()) {
		std::lock_guard<std::mutex> lock(mutex_);
		segments_.clear();
		current_flip_ = flip_serial;
		return frame;
	}
	std::lock_guard<std::mutex> lock(mutex_);
	counters_.windows_total++;
	current_flip_ = flip_serial;
	bool any_native = false;
	for (Segment& segment : segments_) {
		if (segment.nodes.empty()) continue;
		SegmentResult result;
		result.op_count = segment.nodes.size();
		result.submit_serial = segment.submit_serial;
		counters_.segments_total++;
		const bool allow_native = options.allow_native_replay && allow_native_replay_;
		const PassTemplate* matched = nullptr;
		const bool structural = MatchSegment(segment, matched);
		if (!structural) {
			result.decision = SegmentDecision::NoTemplateMatch;
		} else {
			counters_.templates_matched++;
			result.template_id = matched->id;
			bool hooks_present = true;
			for (const PassNode& node : segment.nodes) {
				if (!node.has_hook()) hooks_present = false;
			}
			if (!hooks_present) {
				counters_.hooks_missing++;
				counters_.templates_validation_failed++;
				result.decision = SegmentDecision::TemplateMismatch;
			} else if (!allow_native) {
				result.decision = SegmentDecision::RecordingOnly;
			} else {
				SegmentResult native_result = result;
				if (ExecuteSegmentNative(segment, *matched, options, native_result)) {
					result = native_result;
					counters_.segments_native++;
					any_native = true;
					for (const PassNode& node : segment.nodes) {
						counters_.passes_native++;
						CountKind(counters_.native_by_kind, node.kind);
						switch (node.kind) {
							case PassKind::Draw:
							case PassKind::DrawIndexed:
							case PassKind::MeshReadback: frame.native_draws++; break;
							case PassKind::Compute:
							case PassKind::ComputeIndirect:
							case PassKind::MeshDispatch:
							case PassKind::PrefixScan:
							case PassKind::Visibility:
							case PassKind::IndirectArgs:
							case PassKind::GeometryPrep: frame.native_dispatches++; break;
							default: break;
						}
					}
				} else {
					counters_.templates_validation_failed++;
					result.decision = native_result.decision;
					// Ops before a mid-segment hook failure already ran
					// natively; count exactly those, translate the rest.
					size_t done = native_result.native_ops;
					for (size_t i = 0; i < segment.nodes.size(); ++i) {
						if (i < done) {
							counters_.passes_native++;
							CountKind(counters_.native_by_kind, segment.nodes[i].kind);
						} else {
							counters_.passes_translated++;
							CountKind(counters_.translated_by_kind, segment.nodes[i].kind);
						}
					}
					result.native_ops = done;
				}
			}
		}
		if (result.decision != SegmentDecision::NativeExecuted && structural && allow_native &&
		    result.decision != SegmentDecision::NativeHookFailed && result.native_ops == 0) {
			for (const PassNode& node : segment.nodes) {
				counters_.passes_translated++;
				CountKind(counters_.translated_by_kind, node.kind);
			}
		} else if (!structural || !allow_native) {
			for (const PassNode& node : segment.nodes) {
				counters_.passes_translated++;
				CountKind(counters_.translated_by_kind, node.kind);
			}
		}
		if (result.decision == SegmentDecision::NativeExecuted) {
			frame.native_segments++;
		} else {
			frame.translated_segments++;
		}
		if (result.decision != SegmentDecision::NativeExecuted) {
			// Ops before a mid-segment hook failure already ran natively;
			// only the remainder is translated work for the caller.
			for (size_t ni = result.native_ops; ni < segment.nodes.size(); ++ni) {
				const PassNode& node = segment.nodes[ni];
				switch (node.kind) {
					case PassKind::Draw:
					case PassKind::DrawIndexed:
					case PassKind::MeshReadback: frame.translated_draws++; break;
					case PassKind::Compute:
					case PassKind::ComputeIndirect:
					case PassKind::MeshDispatch:
					case PassKind::PrefixScan:
					case PassKind::Visibility:
					case PassKind::IndirectArgs:
					case PassKind::GeometryPrep: frame.translated_dispatches++; break;
					default: break;
				}
			}
		}
		frame.segments.push_back(result);
	}
	if (any_native) counters_.windows_native++;
	segments_.clear();
	return frame;
}

RenderGraphCounters RenderGraph::Snapshot() const noexcept {
	RenderGraphCounters out;
	out.windows_total = counters_.windows_total.load();
	out.windows_native = counters_.windows_native.load();
	out.segments_total = counters_.segments_total.load();
	out.segments_native = counters_.segments_native.load();
	out.passes_native = counters_.passes_native.load();
	out.passes_translated = counters_.passes_translated.load();
	out.ops_recorded = counters_.ops_recorded.load();
	out.templates_matched = counters_.templates_matched.load();
	out.templates_validation_failed = counters_.templates_validation_failed.load();
	out.hooks_missing = counters_.hooks_missing.load();
	out.hooks_failed = counters_.hooks_failed.load();
	out.broker_attach_failures = counters_.broker_attach_failures.load();
	out.broker_acquire_failures = counters_.broker_acquire_failures.load();
	out.ranges_unresolved = counters_.ranges_unresolved.load();
	out.submit_boundaries = counters_.submit_boundaries.load();
	for (size_t i = 0; i < kPassKindCount; ++i) {
		out.native_by_kind[i] = counters_.native_by_kind[i].load();
		out.translated_by_kind[i] = counters_.translated_by_kind[i].load();
	}
	return out;
}

size_t RenderGraph::pending_op_count() const {
	std::lock_guard<std::mutex> lock(mutex_);
	size_t total = 0;
	for (const Segment& segment : segments_) total += segment.nodes.size();
	return total;
}

// --- Recorder seam ---------------------------------------------------------

namespace {
std::mutex        g_seam_mutex;
RenderGraphSeam   g_seam;
std::atomic<bool> g_seam_present{false};

void SeamOnOp(void* ctx, const PassNodeDesc& desc) {
	auto* graph = static_cast<RenderGraph*>(ctx);
	(void)graph->NoteOp(desc);
}
void SeamOnSubmit(void* ctx, uint64_t /*tick*/, uint64_t submit_serial) {
	auto* graph = static_cast<RenderGraph*>(ctx);
	graph->NoteSubmitBoundary(submit_serial);
}
void SeamOnTick(void* ctx, uint64_t tick, uint64_t flip_serial) {
	auto* graph = static_cast<RenderGraph*>(ctx);
	graph->BeginTick(tick, flip_serial);
}
} // namespace

bool RegisterRenderGraphRecorderSeam(RenderGraphSeam seam) {
	std::lock_guard<std::mutex> lock(g_seam_mutex);
	if (g_seam_present.load()) return false;
	g_seam = seam;
	g_seam_present.store(true);
	return true;
}

RenderGraphSeam MakeRenderGraphRecorderSeam(RenderGraph* graph) noexcept {
	RenderGraphSeam seam;
	seam.ctx = graph;
	seam.on_op = &SeamOnOp;
	seam.on_submit = &SeamOnSubmit;
	seam.on_tick = &SeamOnTick;
	return seam;
}

bool RenderGraphSeamRegistered() noexcept { return g_seam_present.load(); }

void NotifyRenderGraphOp(const PassNodeDesc& desc) noexcept {
	if (!g_seam_present.load()) return;
	std::lock_guard<std::mutex> lock(g_seam_mutex);
	if (g_seam.on_op != nullptr) g_seam.on_op(g_seam.ctx, desc);
}

void NotifyRenderGraphSubmit(uint64_t tick, uint64_t submit_serial) noexcept {
	if (!g_seam_present.load()) return;
	std::lock_guard<std::mutex> lock(g_seam_mutex);
	if (g_seam.on_submit != nullptr) g_seam.on_submit(g_seam.ctx, tick, submit_serial);
}

void NotifyRenderGraphTickBegin(uint64_t tick, uint64_t flip_serial) noexcept {
	if (!g_seam_present.load()) return;
	std::lock_guard<std::mutex> lock(g_seam_mutex);
	if (g_seam.on_tick != nullptr) g_seam.on_tick(g_seam.ctx, tick, flip_serial);
}

} // namespace Libs::Graphics::NativeBackend
