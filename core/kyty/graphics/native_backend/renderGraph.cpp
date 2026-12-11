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
	if (step.pin_guest_shader_addr && step.pin_guest_shader_addr_value != node.guest_shader_addr) return false;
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

PassNode PassNodeFromDesc(const PassNodeDesc& desc) {
	PassNode node;
	node.kind = desc.kind;
	node.shader_hash = desc.shader_hash;
	node.guest_shader_addr = desc.guest_shader_addr;
	node.guest_shader2_addr = desc.guest_shader2_addr;
	node.queue = desc.queue;
	node.guest_pc = desc.guest_pc;
	node.flags = desc.flags;
	node.dim_x = desc.dim_x;
	node.dim_y = desc.dim_y;
	node.dim_z = desc.dim_z;
	node.vertex_count = desc.vertex_count;
	node.index_count = desc.index_count;
	node.instance_count = desc.instance_count;
	node.tick = desc.tick;
	node.flip_serial = desc.flip_serial;
	node.submit_serial = desc.submit_serial;
	node.inputs.assign(desc.inputs.begin(), desc.inputs.end());
	node.outputs.assign(desc.outputs.begin(), desc.outputs.end());
	node.hook = desc.hook;
	node.hook_ctx = desc.hook_ctx;
	node.tag.assign(desc.tag);
	return node;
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
	PassNode node = PassNodeFromDesc(desc);
	node.id.value = next_pass_id_++;
	if (node.tick == 0) node.tick = current_tick_;
	if (node.flip_serial == 0) node.flip_serial = current_flip_;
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

bool RenderGraph::MatchNodes(std::span<const PassNode> nodes, uint64_t* matched_template_id) const {
	if (matched_template_id != nullptr) *matched_template_id = 0;
	if (nodes.empty()) return false;
	std::lock_guard<std::mutex> lock(mutex_);
	Segment segment;
	segment.nodes.assign(nodes.begin(), nodes.end());
	const PassTemplate* matched = nullptr;
	if (!MatchSegment(segment, matched)) return false;
	counters_.templates_matched++;
	if (matched_template_id != nullptr) *matched_template_id = matched->id;
	return true;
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
		auto release_held = [&]() -> bool {
			if (broker_ == nullptr) return true;
			// S4: a failed Release must not be invisible. Attempt every held
			// token, log each failure (throttled), and report aggregate
			// success so the success path can withhold native-completion
			// counting. No existing counter field fits a release failure
			// (broker_attach/acquire_failures measure earlier phases), so
			// accounting is via this log plus the caller's segment-failure
			// decision; held is still cleared as before.
			bool all_ok = true;
			for (auto it = held.rbegin(); it != held.rend(); ++it) {
				const StatusResult released = broker_->Release(*it);
				if (released.ok) continue;
				all_ok = false;
				static std::atomic<uint64_t> release_fail_lines{0}; // (function-static: process-wide throttle)
				const uint64_t line = release_fail_lines.fetch_add(1, std::memory_order_relaxed) + 1;
				if (line <= 64 || (line % 256) == 0) {
					std::fprintf(stderr,
					             "[render-graph] release-failed pass=%llu token=%llu backing=%llu "
					             "generation=%u owner=%s status=%s\n",
					             static_cast<unsigned long long>(node.id.value),
					             static_cast<unsigned long long>(it->token_id),
					             static_cast<unsigned long long>(it->handle.backing_id),
					             static_cast<unsigned int>(it->handle.generation),
					             ToString(it->owner),
					             ToString(released.error));
					std::fflush(stderr);
				}
			}
			held.clear();
			return all_ok;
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
		if (!release_held()) {
			// Hook ran but a token release failed: do not count this op as
			// native-completed. Abort as BrokerRejected; EndTick then counts
			// templates_validation_failed and translates this and the
			// remaining ops (native_ops counts only prior successful ops).
			if (broker_ != nullptr) (void)broker_->ClearPassUsage(node.id);
			result.decision = SegmentDecision::BrokerRejected;
			return false;
		}
		result.native_ops++;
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
		// Set by the failed-execute branch, which already accounts every op
		// (native prefix + translated remainder). The post-branch below must
		// not count those ops a second time when done == 0.
		bool ops_already_counted = false;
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
					ops_already_counted = true;
				}
			}
		}
		if (!ops_already_counted && result.decision != SegmentDecision::NativeExecuted && structural &&
		    allow_native && result.decision != SegmentDecision::NativeHookFailed &&
		    result.native_ops == 0) {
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

// --- Production submit-path recorder (RG-INTEGRATE) -------------------------

StepKey StepKeyOf(const PassNode& node) noexcept {
	StepKey key;
	key.kind = node.kind;
	key.shader_hash = node.shader_hash;
	key.guest_shader_addr = node.guest_shader_addr;
	key.guest_shader2_addr = node.guest_shader2_addr;
	key.queue = node.queue;
	key.flags = node.flags;
	key.dim_x = node.dim_x;
	key.dim_y = node.dim_y;
	key.dim_z = node.dim_z;
	key.vertex_count = node.vertex_count;
	key.index_count = node.index_count;
	key.instance_count = node.instance_count;
	return key;
}

StepKey StepKeyOf(const PassNodeDesc& desc) noexcept {
	StepKey key;
	key.kind = desc.kind;
	key.shader_hash = desc.shader_hash;
	key.guest_shader_addr = desc.guest_shader_addr;
	key.guest_shader2_addr = desc.guest_shader2_addr;
	key.queue = desc.queue;
	key.flags = desc.flags;
	key.dim_x = desc.dim_x;
	key.dim_y = desc.dim_y;
	key.dim_z = desc.dim_z;
	key.vertex_count = desc.vertex_count;
	key.index_count = desc.index_count;
	key.instance_count = desc.instance_count;
	return key;
}

uint64_t TemplateFingerprint(std::span<const StepKey> steps) noexcept {
	// FNV-1a 64. Mix count first so prefix sequences cannot alias by length.
	uint64_t h = 1469598103934665603ull;
	auto mix = [&h](uint64_t v) noexcept {
		for (int i = 0; i < 8; ++i) {
			h ^= (v >> (i * 8)) & 0xffull;
			h *= 1099511628211ull;
		}
	};
	mix(static_cast<uint64_t>(steps.size()));
	for (const StepKey& step : steps) {
		mix(static_cast<uint64_t>(step.kind));
		mix(step.shader_hash);
		mix(step.guest_shader_addr);
		mix(step.guest_shader2_addr);
		mix(step.queue);
		mix(step.flags);
		mix(step.dim_x);
		mix(step.dim_y);
		mix(step.dim_z);
		mix(step.vertex_count);
		mix(step.index_count);
		mix(step.instance_count);
	}
	return h;
}

// RG-ACT: FNV-1a 64 over the step count and each step's guest_shader_addr /
// guest_shader2_addr sequence. TemplateFingerprint already mixes these
// fields; this explicit addr-seq hash is the second half of the pin key so
// a pinned hit is keyed on the guest-binding sequence itself, and the
// stored steps are still re-verified with exact StepKey equality.
static uint64_t GuestAddrSeqHash(std::span<const StepKey> steps) noexcept {
	uint64_t h = 1469598103934665603ull;
	auto mix = [&h](uint64_t v) noexcept {
		for (int i = 0; i < 8; ++i) {
			h ^= (v >> (i * 8)) & 0xffull;
			h *= 1099511628211ull;
		}
	};
	mix(static_cast<uint64_t>(steps.size()));
	for (const StepKey& step : steps) {
		mix(step.guest_shader_addr);
		mix(step.guest_shader2_addr);
	}
	return h;
}

std::string FormatRenderGraphProductionCounters(const RenderGraphProductionCounters& c) {
	char buf[768];
	std::snprintf(buf, sizeof(buf),
	              "[render-graph] submitted=%llu recorded_seg=%llu recorded_ops=%llu matched=%llu "
	              "mismatched=%llu catalog=%llu new=%llu dropped=%llu overflow_ops=%llu suppressed=%llu "
	              "pinned=%llu pinned_matched=%llu pinned_evicted=%llu",
	              static_cast<unsigned long long>(c.submitted),
	              static_cast<unsigned long long>(c.recorded_segments),
	              static_cast<unsigned long long>(c.recorded_ops),
	              static_cast<unsigned long long>(c.matched),
	              static_cast<unsigned long long>(c.mismatched),
	              static_cast<unsigned long long>(c.catalog_matched),
	              static_cast<unsigned long long>(c.new_templates),
	              static_cast<unsigned long long>(c.dropped),
	              static_cast<unsigned long long>(c.overflow_ops),
	              static_cast<unsigned long long>(c.suppressed),
	              static_cast<unsigned long long>(c.pinned_templates),
	              static_cast<unsigned long long>(c.pinned_matched),
	              static_cast<unsigned long long>(c.pinned_evicted));
	return buf;
}

bool RenderGraphReplayEnabledFromEnv() noexcept {
	return RenderGraphEnvValueEnabled(std::getenv("KYTY_NATIVE_BACKEND_RENDER_GRAPH_REPLAY"));
}

bool RenderGraphRecorder::TryReplaySegment(const RenderGraphReplayRequest& request) const noexcept {
	// Stub contract (see header): this phase always falls back. The env
	// gate and hook are rechecked here so a future wiring phase can arm
	// replay by registering a hook without changing call sites; the hook
	// itself must re-verify the exact fingerprint/step sequence before
	// recording anything, and false must mean "nothing was recorded".
	if (!RenderGraphReplayEnabledFromEnv()) return false;
	if (replay_fn_ == nullptr) return false;
	if (request.steps.empty()) return false;
	return replay_fn_(replay_ctx_, request);
}

void RenderGraphRecorder::SetExportFilePath(std::string path) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (export_file_ != nullptr) {
		std::fclose(export_file_);
		export_file_ = nullptr;
	}
	export_path_ = std::move(path);
	export_init_done_ = false;
}

RecordResult RenderGraphRecorder::RecordSubmit(std::span<const PassNodeDesc> ops, uint64_t tick,
                                               uint64_t submit_serial, uint32_t overflow_ops) {
	RecordResult result;
	result.step_count = ops.size();
	if (graph_ != nullptr && !graph_->enabled()) {
		result.outcome = RecordOutcome::Disabled;
		return result;
	}
	if (graph_ == nullptr && !RenderGraphEnabledFromEnv()) {
		result.outcome = RecordOutcome::Disabled;
		return result;
	}
	counters_.submitted++;
	counters_.overflow_ops += overflow_ops;
	if (ops.empty()) {
		result.outcome = RecordOutcome::Empty;
		return result;
	}
	if (ops.size() > kMaxOpsPerSegment) {
		counters_.dropped++;
		result.outcome = RecordOutcome::TooLarge;
		return result;
	}
	std::unique_lock lock(mutex_, std::try_to_lock);
	if (!lock.owns_lock()) {
		counters_.dropped++;
		result.outcome = RecordOutcome::Contended;
		return result;
	}
	// Bounded local work: <=1024 StepKeys, one catalog match scan, one ring
	// probe. Still under the recorder mutex (lock order recorder -> graph).
	std::vector<StepKey> keys;
	keys.reserve(ops.size());
	for (const PassNodeDesc& desc : ops) keys.push_back(StepKeyOf(desc));
	const uint64_t fingerprint = TemplateFingerprint(keys);
	result.fingerprint = fingerprint;
	counters_.recorded_segments++;
	counters_.recorded_ops += ops.size();

	bool observed_repeat = false;
	bool fingerprint_collision = false;
	const auto found = by_fingerprint_.find(fingerprint);
	if (found != by_fingerprint_.end()) {
		const RingSlot& slot = ring_[found->second];
		// Exact step-sequence equality. Stored steps may be truncated for
		// very long segments; then the 64-bit fingerprint over the FULL
		// sequence plus the stored prefix must both agree. A true
		// fingerprint collision (same hash, different sequence) is never
		// a hit and never overwrites the existing ring entry.
		if (slot.occupied) {
			const bool length_ok =
			    slot.entry.steps_truncated ? slot.entry.steps.size() <= keys.size()
			                               : slot.entry.steps.size() == keys.size();
			bool equal = length_ok;
			if (equal) {
				for (size_t i = 0; i < slot.entry.steps.size(); ++i) {
					if (!(slot.entry.steps[i] == keys[i])) {
						equal = false;
						break;
					}
				}
			}
			observed_repeat = equal;
			fingerprint_collision = !equal;
			if (observed_repeat) {
				result.observed_id = slot.entry.observed_id;
			}
		}
	}
	uint64_t ring_observed_count = 0; // RG-ACT: count after any repeat bump
	bool     ring_truncated = false;  // RG-ACT: stored ring steps truncated?
	if (observed_repeat) {
		RingSlot& slot = ring_[by_fingerprint_[fingerprint]];
		slot.entry.observed_count++;
		slot.entry.last_submit_serial = submit_serial;
		slot.entry.last_tick = tick;
		ring_observed_count = slot.entry.observed_count;
		ring_truncated = slot.entry.steps_truncated;
	}

	// RG-ACT pinned-catalog probe (before the registered-catalog scan: an
	// exact pinned hit is seam-native and cheaper, and skipping MatchNodes
	// on a pinned hit keeps the graph templates_matched counter meaning
	// "registered catalog" only). Key = fingerprint + guest-addr-seq hash;
	// hit additionally requires exact stored StepKey equality (pinned
	// entries are never truncated, so no prefix-only acceptance here).
	const PinKey pin_key{fingerprint, GuestAddrSeqHash(keys)};
	bool pinned_hit = false;
	if (const auto pit = pinned_by_key_.find(pin_key); pit != pinned_by_key_.end()) {
		PinnedSlot& pslot = pinned_[pit->second];
		if (pslot.occupied && pslot.entry.fingerprint == fingerprint &&
		    pslot.entry.steps.size() == keys.size()) {
			bool equal = true;
			for (size_t i = 0; i < keys.size(); ++i) {
				if (!(pslot.entry.steps[i] == keys[i])) {
					equal = false;
					break;
				}
			}
			if (equal) {
				pinned_hit = true;
				pslot.entry.hit_count++;
				result.pinned_template_id = pslot.entry.pinned_id;
			}
		}
	}

	uint64_t catalog_template_id = 0;
	bool catalog_hit = false;
	if (graph_ != nullptr && !pinned_hit) {
		std::vector<PassNode> nodes;
		nodes.reserve(ops.size());
		for (const PassNodeDesc& desc : ops) {
			PassNode node = PassNodeFromDesc(desc);
			node.tick = tick;
			node.submit_serial = submit_serial;
			nodes.push_back(std::move(node));
		}
		catalog_hit = graph_->MatchNodes(nodes, &catalog_template_id);
	}
	result.catalog_template_id = catalog_template_id;

	RecordOutcome outcome;
	if (pinned_hit) {
		// RG-ACT: subsequent exact submit of a pinned sequence. Distinct
		// outcome/counter from ObservedRepeat; also folded into
		// catalog_matched so the periodic summary's catalog= rises.
		outcome = RecordOutcome::PinnedCatalogHit;
		counters_.catalog_matched++;
		counters_.pinned_matched++;
	} else if (catalog_hit) {
		outcome = RecordOutcome::CatalogHit;
		counters_.catalog_matched++;
	} else if (observed_repeat) {
		outcome = RecordOutcome::ObservedRepeat;
	} else {
		outcome = RecordOutcome::NewObserved;
	}
	if (pinned_hit || catalog_hit || observed_repeat) {
		counters_.matched++;
	} else {
		counters_.mismatched++;
	}
	result.outcome = outcome;

	// RG-ACT pinning from observed repeats: this submit is the first exact
	// repeat (observed_count reached kPinMinObservedCount) of a sequence
	// that is neither already pinned nor matched by the registered
	// catalog. Register it in the bounded pinned catalog (FIFO
	// evict-oldest) keyed by (fingerprint, guest-addr-seq hash), storing
	// the full current StepKey list (exact step list -- guest addrs, dims,
	// queue, counts -- because exact equality with the ring entry was
	// just verified). Truncated/long sequences are never pinned: a
	// prefix-only pin would not prove the tail. The pinning submit itself
	// keeps outcome ObservedRepeat; only SUBSEQUENT submits report
	// PinnedCatalogHit. Log-only: nothing is replayed or suppressed.
	bool just_pinned = false;
	if (observed_repeat && !pinned_hit && !catalog_hit && !ring_truncated &&
	    ring_observed_count >= kPinMinObservedCount &&
	    pinned_by_key_.find(pin_key) == pinned_by_key_.end()) {
		PinnedSlot& pslot = pinned_[pinned_next_slot_];
		if (pslot.occupied) {
			const PinKey evict_key{pslot.entry.fingerprint, pslot.entry.addr_seq_hash};
			const auto evicted = pinned_by_key_.find(evict_key);
			if (evicted != pinned_by_key_.end() && evicted->second == pinned_next_slot_) {
				pinned_by_key_.erase(evicted);
			}
			counters_.pinned_evicted++;
		}
		pslot.entry.fingerprint = fingerprint;
		pslot.entry.addr_seq_hash = pin_key.addr_seq_hash;
		pslot.entry.pinned_id = next_pinned_id_++;
		pslot.entry.observed_id = result.observed_id;
		pslot.entry.hit_count = 0;
		pslot.entry.pinned_submit_serial = submit_serial;
		pslot.entry.pinned_tick = tick;
		pslot.entry.steps = keys;
		pslot.occupied = true;
		pinned_by_key_[pin_key] = pinned_next_slot_;
		pinned_next_slot_ = (pinned_next_slot_ + 1) % kMaxPinnedTemplates;
		result.pinned_template_id = pslot.entry.pinned_id;
		counters_.pinned_templates++;
		just_pinned = true;
	}

	if (fingerprint_collision) {
		// Same fingerprint, different sequence: keep the original entry,
		// drop this classification insert (counted), never a hit.
		counters_.dropped++;
	} else if (!observed_repeat) {
		// First sight: insert into the bounded FIFO ring (evict oldest).
		RingSlot& slot = ring_[ring_next_slot_];
		if (slot.occupied) {
			const auto evicted = by_fingerprint_.find(slot.entry.fingerprint);
			if (evicted != by_fingerprint_.end() && evicted->second == ring_next_slot_) {
				by_fingerprint_.erase(evicted);
			}
		}
		slot.entry.fingerprint = fingerprint;
		slot.entry.observed_id = next_observed_id_++;
		slot.entry.observed_count = 1;
		slot.entry.first_submit_serial = submit_serial;
		slot.entry.last_submit_serial = submit_serial;
		slot.entry.first_tick = tick;
		slot.entry.last_tick = tick;
		const size_t stored = keys.size() < kMaxStoredSteps ? keys.size() : kMaxStoredSteps;
		slot.entry.steps.assign(keys.begin(), keys.begin() + static_cast<std::ptrdiff_t>(stored));
		slot.entry.steps_truncated = keys.size() > stored;
		slot.occupied = true;
		by_fingerprint_[fingerprint] = ring_next_slot_;
		ring_next_slot_ = (ring_next_slot_ + 1) % kMaxTemplates;
		result.observed_id = slot.entry.observed_id;
		counters_.new_templates++;

		// Optional JSONL export (new templates only; bounded by stored steps).
		if (!export_init_done_) {
			export_init_done_ = true;
			if (export_path_.empty()) {
				if (const char* env = std::getenv("KYTY_RENDER_GRAPH_FILE"); env != nullptr && env[0] != '\0') {
					export_path_ = env;
				}
			}
			if (!export_path_.empty()) export_file_ = std::fopen(export_path_.c_str(), "a");
		}
		if (export_file_ != nullptr) {
			std::fprintf(export_file_,
			             "{\"type\":\"render-graph-template\",\"fingerprint\":\"0x%016llx\","
			             "\"observed_id\":%llu,\"first_submit\":%llu,\"tick\":%llu,\"steps\":%llu,"
			             "\"stored_steps\":%llu,\"truncated\":%d,\"catalog_template\":%llu,\"ops\":[",
			             static_cast<unsigned long long>(fingerprint),
			             static_cast<unsigned long long>(slot.entry.observed_id),
			             static_cast<unsigned long long>(submit_serial),
			             static_cast<unsigned long long>(tick),
			             static_cast<unsigned long long>(keys.size()),
			             static_cast<unsigned long long>(slot.entry.steps.size()),
			             slot.entry.steps_truncated ? 1 : 0,
			             static_cast<unsigned long long>(catalog_template_id));
			bool first = true;
			for (const StepKey& key : slot.entry.steps) {
				std::fprintf(export_file_,
				             "%s{\"kind\":\"%s\",\"shader_hash\":\"0x%016llx\","
				             "\"guest_shader\":\"0x%016llx\",\"guest_shader2\":\"0x%016llx\","
				             "\"flags\":%u,\"dim\":[%u,%u,%u],\"vert\":%u,\"idx\":%u,\"inst\":%u}",
				             first ? "" : ",",
				             ToString(key.kind),
				             static_cast<unsigned long long>(key.shader_hash),
				             static_cast<unsigned long long>(key.guest_shader_addr),
				             static_cast<unsigned long long>(key.guest_shader2_addr),
				             key.flags, key.dim_x, key.dim_y, key.dim_z,
				             key.vertex_count, key.index_count, key.instance_count);
				first = false;
			}
			if (std::fputs("]}\n", export_file_) == EOF) {
				counters_.dropped++;
			} else {
				std::fflush(export_file_);
			}
		}
	}

	// RG-ACT pin registration line (throttled like hit lines; the pinning
	// submit's own hit line below also carries pinned=<id>).
	if (just_pinned) {
		static std::atomic<uint64_t> pin_lines{0}; // (function-static: process-wide throttle)
		const uint64_t pin_line = pin_lines.fetch_add(1, std::memory_order_relaxed) + 1;
		if (pin_line <= 64 || (pin_line % 256) == 0) {
			std::fprintf(stderr,
			             "[render-graph] pinned-catalog pinned=%llu observed=%llu "
			             "fingerprint=0x%016llx steps=%llu submit=%llu tick=%llu\n",
			             static_cast<unsigned long long>(result.pinned_template_id),
			             static_cast<unsigned long long>(result.observed_id),
			             static_cast<unsigned long long>(fingerprint),
			             static_cast<unsigned long long>(keys.size()),
			             static_cast<unsigned long long>(submit_serial),
			             static_cast<unsigned long long>(tick));
			std::fflush(stderr);
		}
	}

	// Throttled candidate logging (stderr). Lock order: recorder mutex held.
	if (outcome == RecordOutcome::CatalogHit || outcome == RecordOutcome::ObservedRepeat ||
	    outcome == RecordOutcome::PinnedCatalogHit) {
		static std::atomic<uint64_t> hit_lines{0}; // (function-static: process-wide throttle)
		const uint64_t hit = hit_lines.fetch_add(1, std::memory_order_relaxed) + 1;
		if (hit <= 64 || (hit % 256) == 0) {
			std::fprintf(stderr,
			             "[render-graph] template-hit candidate observed=%llu catalog=%llu "
			             "fingerprint=0x%016llx steps=%llu submit=%llu tick=%llu reason=%s pinned=%llu\n",
			             static_cast<unsigned long long>(result.observed_id),
			             static_cast<unsigned long long>(catalog_template_id),
			             static_cast<unsigned long long>(fingerprint),
			             static_cast<unsigned long long>(keys.size()),
			             static_cast<unsigned long long>(submit_serial),
			             static_cast<unsigned long long>(tick),
			             outcome == RecordOutcome::CatalogHit
			                 ? "catalog-match"
			                 : (outcome == RecordOutcome::PinnedCatalogHit ? "pinned-catalog-hit"
			                                                                : "observed-repeat"),
			             static_cast<unsigned long long>(result.pinned_template_id));
			std::fflush(stderr);
		}
	}
	if ((counters_.submitted.load(std::memory_order_relaxed) % 4096) == 0) {
		RenderGraphProductionCounters snap = Snapshot();
		const std::string text = FormatRenderGraphProductionCounters(snap);
		std::fprintf(stderr, "%s\n", text.c_str());
		std::fflush(stderr);
	}
	return result;
}

RenderGraphProductionCounters RenderGraphRecorder::Snapshot() const noexcept {
	RenderGraphProductionCounters out;
	out.submitted = counters_.submitted.load(std::memory_order_relaxed);
	out.recorded_segments = counters_.recorded_segments.load(std::memory_order_relaxed);
	out.recorded_ops = counters_.recorded_ops.load(std::memory_order_relaxed);
	out.matched = counters_.matched.load(std::memory_order_relaxed);
	out.mismatched = counters_.mismatched.load(std::memory_order_relaxed);
	out.catalog_matched = counters_.catalog_matched.load(std::memory_order_relaxed);
	out.new_templates = counters_.new_templates.load(std::memory_order_relaxed);
	out.dropped = counters_.dropped.load(std::memory_order_relaxed);
	out.overflow_ops = counters_.overflow_ops.load(std::memory_order_relaxed);
	out.suppressed = counters_.suppressed.load(std::memory_order_relaxed);
	out.pinned_templates = counters_.pinned_templates.load(std::memory_order_relaxed);
	out.pinned_matched = counters_.pinned_matched.load(std::memory_order_relaxed);
	out.pinned_evicted = counters_.pinned_evicted.load(std::memory_order_relaxed);
	return out;
}

size_t RenderGraphRecorder::observed_template_count() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return by_fingerprint_.size();
}

std::optional<ObservedTemplate> RenderGraphRecorder::LookupObserved(uint64_t fingerprint) const {
	std::lock_guard<std::mutex> lock(mutex_);
	const auto found = by_fingerprint_.find(fingerprint);
	if (found == by_fingerprint_.end()) return std::nullopt;
	const RingSlot& slot = ring_[found->second];
	if (!slot.occupied) return std::nullopt;
	return slot.entry;
}

// RG-ACT pinned catalog introspection (bounded: <=kMaxPinnedTemplates).
size_t RenderGraphRecorder::pinned_template_count() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return pinned_by_key_.size();
}

std::optional<PinnedTemplate> RenderGraphRecorder::LookupPinned(uint64_t fingerprint) const {
	std::lock_guard<std::mutex> lock(mutex_);
	for (const PinnedSlot& slot : pinned_) {
		if (slot.occupied && slot.entry.fingerprint == fingerprint) return slot.entry;
	}
	return std::nullopt;
}

} // namespace Libs::Graphics::NativeBackend
