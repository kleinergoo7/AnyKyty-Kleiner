#pragma once

// L3-C5: persistent native render-graph foundation (master plan §14 L3-C5,
// §15). Env-gated recorder, OFF by default
// (KYTY_NATIVE_BACKEND_RENDER_GRAPH / KYTY_RAGE_NATIVE_RENDER_GRAPH, same
// value rule as DrawEnabledFromEnv: unset/empty/"0" = off). This file is
// deliberately Vulkan-free: hooks are opaque fn-ptr+context pairs, resource
// ownership goes through the existing ResourceBroker facade (no second
// manager), and template validation reuses
// ResourceBroker::ValidateTemplate. The integrator (main session) wires the
// recorder seam and the CommandScheduler PM4 counters; see
// docs/dev/experimental/l3/RENDER_GRAPH.md for exact sites.
//
// Model:
//   * The builder is fed per-op records through the recorder seam
//     (NotifyRenderGraphOp / RegisterRenderGraphRecorderSeam below) or by
//     direct AddPass() calls. Ops accumulate into submit-delimited segments
//     inside a tick window stamped with (tick, flip).
//   * At EndTick each segment is matched against the registered pass
//     templates (kind + shader hash + optional flags/dim/range pins, with
//     per-step repeat ranges). A match is executed natively ONLY after
//     full validation: every step has a hook, every declared resource
//     range resolves through the broker (attach/declare/acquire), and a
//     stamped broker CommandTemplate (if the template carries one)
//     validates against the live broker. Any mismatch, missing hook,
//     broker rejection or hook failure falls back to per-op translated
//     execution by the caller — never blind replay, never partial clamping.
//   * When the recorder is disabled NoteOp is an immediate no-op (no
//     allocation, no storage), so the frozen path is untouched.

#include "graphics/native_backend/resourceBroker/commandTemplate.h"
#include "graphics/native_backend/resourceBroker/resourceTypes.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics::NativeBackend {

class ResourceBroker;

enum class PassKind : uint8_t {
	Unknown = 0,
	Compute,          // DISPATCH Compute (direct)
	ComputeIndirect,  // DISPATCH ComputeIndirect
	Draw,             // DRAW Draw (non-indexed)
	DrawIndexed,      // DRAW DrawIndexed
	MeshDispatch,     // mesh-as-compute dispatch (breadcrumb MeshDispatch)
	MeshReadback,     // mesh readback draw (breadcrumb MeshReadback)
	CompositePresent, // native composite present arm
	PrefixScan,       // L3-C1 prefix-sum replacement (guest 0x817d…)
	Visibility,       // L3-C2 visibility compaction (guest 0xfb3c…)
	IndirectArgs,     // L3-C3 indirect-args finalizer (guest 0xd812…)
	GeometryPrep,     // L3-C4 meshlet/geometry prep compute
	GenericNative,    // integrator-classified native op with no guest kind
};
inline constexpr size_t kPassKindCount = 13;
[[nodiscard]] inline const char* ToString(PassKind kind) noexcept {
	switch (kind) {
		case PassKind::Unknown: return "Unknown";
		case PassKind::Compute: return "Compute";
		case PassKind::ComputeIndirect: return "ComputeIndirect";
		case PassKind::Draw: return "Draw";
		case PassKind::DrawIndexed: return "DrawIndexed";
		case PassKind::MeshDispatch: return "MeshDispatch";
		case PassKind::MeshReadback: return "MeshReadback";
		case PassKind::CompositePresent: return "CompositePresent";
		case PassKind::PrefixScan: return "PrefixScan";
		case PassKind::Visibility: return "Visibility";
		case PassKind::IndirectArgs: return "IndirectArgs";
		case PassKind::GeometryPrep: return "GeometryPrep";
		case PassKind::GenericNative: return "GenericNative";
	}
	return "UnknownPassKind";
}

// One guest-addressed resource range touched by a pass. `name` optionally
// binds the range to a BindingRequirement name for broker-template
// validation. `backing_id_hint` is used when no resolver is registered;
// the graph's resolver callback (guest range -> backing_id) wins when set.
struct ResourceRange {
	uint64_t              guest_addr = 0;
	uint64_t              size_bytes = 0;
	uint64_t              backing_id_hint = 0;
	AccessMode            access = AccessMode::Read;
	PipelineStageAbstract stage = PipelineStageAbstract::ComputeShader;
	std::string           name;
	std::string           format_tag;
	[[nodiscard]] bool    valid() const noexcept { return guest_addr != 0 && size_bytes != 0; }
	[[nodiscard]] bool    overlaps(const ResourceRange& other) const noexcept {
		return valid() && other.valid() && guest_addr < other.guest_addr + other.size_bytes &&
		       other.guest_addr < guest_addr + size_bytes;
	}
};

// Native op hook: records/executes this one pass natively. Returns true iff
// the op was fully executed natively. The hook owns its context object;
// contexts must outlive the tick window. Plain fn-ptr (no std::function):
// the kyty_gpu build is -fno-exceptions/-fno-rtti and these are stored in
// hot-path records. Hooks must validate before recording any GPU work: a
// hook returning false mid-segment stops native execution of that segment
// (already-run hooks cannot be un-run) and the segment falls back for its
// remaining ops; the graph counts the failure (hooks_failed).
struct PassNode;
using RenderGraphOpFn = bool (*)(void* ctx, const PassNode& node);

struct PassNode {
	PassId                    id{}; // broker PassId value == graph-monotonic id
	PassKind                  kind = PassKind::Unknown;
	uint64_t                  shader_hash = 0; // breadcrumb sh0, 0 = unknown
	uint64_t                  guest_pc = 0;    // builder-trace origin, 0 = unknown
	uint32_t                  flags = 0;       // breadcrumb flags word
	uint32_t                  dim_x = 0, dim_y = 0, dim_z = 0;
	uint32_t                  vertex_count = 0, index_count = 0, instance_count = 1;
	uint64_t                  tick = 0;         // tick stamp at NoteOp time
	uint64_t                  flip_serial = 0;  // flip stamp of the enclosing window
	uint64_t                  submit_serial = 0;
	std::vector<ResourceRange> inputs;
	std::vector<ResourceRange> outputs;
	RenderGraphOpFn           hook = nullptr;
	void*                     hook_ctx = nullptr;
	std::string               tag; // integrator template-key tag (free text)

	[[nodiscard]] bool has_hook() const noexcept { return hook != nullptr; }
};

// Builder-friendly description handed to the recorder seam. Ranges are
// referenced (not copied) by the seam call; RenderGraph copies them into
// the stored node. tick/flip/submit stamps of 0 mean "use the window's".
struct PassNodeDesc {
	PassKind                          kind = PassKind::Unknown;
	uint64_t                          shader_hash = 0;
	uint64_t                          guest_pc = 0;
	uint32_t                          flags = 0;
	uint32_t                          dim_x = 0, dim_y = 0, dim_z = 0;
	uint32_t                          vertex_count = 0, index_count = 0, instance_count = 1;
	uint64_t                          tick = 0, flip_serial = 0, submit_serial = 0;
	std::span<const ResourceRange>    inputs{};
	std::span<const ResourceRange>    outputs{};
	RenderGraphOpFn                   hook = nullptr;
	void*                             hook_ctx = nullptr;
	std::string_view                  tag{};
};

enum class DimMatchMode : uint8_t { Any = 0, Exact };

struct PassTemplateStep {
	PassKind     kind = PassKind::Unknown;
	uint64_t     shader_hash = 0; // 0 = any shader for this kind
	bool         pin_flags = false;
	uint32_t     flags = 0;
	uint32_t     flags_mask = 0xFFFFFFFFu;
	DimMatchMode dim_mode = DimMatchMode::Any;
	uint32_t     dim_x = 0, dim_y = 0, dim_z = 0;
	// Optional pin on the node's first input range (exact addr+size).
	bool         pin_first_input = false;
	uint64_t     pin_input_addr = 0;
	uint64_t     pin_input_size = 0;
	// Repeat range for this step (1..1 = exactly once). Adjacent steps must
	// differ in (kind, shader_hash) so greedy matching is unambiguous.
	uint32_t     min_repeats = 1;
	uint32_t     max_repeats = 1;
	std::string  name;
};

// A recurring multi-op sequence (one submit segment in the observed data).
// `broker_template` is executed only after ValidateTemplate succeeds
// against the live broker; an absent broker template still requires the
// full resolve/declare/acquire path per node when a broker is attached.
struct PassTemplate {
	uint64_t                    id = 0;
	std::string                 name;
	std::vector<PassTemplateStep> steps;
	std::optional<CommandTemplate> broker_template;
	// Provenance counters from the offline analysis (0 = not measured).
	uint64_t observed_submit_segments = 0;
};

enum class SegmentDecision : uint8_t {
	Disabled = 0,          // recorder off; nothing stored or executed
	RecordingOnly,         // stored, native replay not allowed (shadow mode)
	NoTemplateMatch,       // no registered template matched -> translated
	TemplateMismatch,      // a template matched structurally but failed validation
	NativeExecuted,        // all step hooks ran natively
	NativeHookFailed,      // a hook returned false mid-segment
	BrokerRejected,        // resolve/declare/acquire/validate failed
};
[[nodiscard]] inline const char* ToString(SegmentDecision decision) noexcept {
	switch (decision) {
		case SegmentDecision::Disabled: return "Disabled";
		case SegmentDecision::RecordingOnly: return "RecordingOnly";
		case SegmentDecision::NoTemplateMatch: return "NoTemplateMatch";
		case SegmentDecision::TemplateMismatch: return "TemplateMismatch";
		case SegmentDecision::NativeExecuted: return "NativeExecuted";
		case SegmentDecision::NativeHookFailed: return "NativeHookFailed";
		case SegmentDecision::BrokerRejected: return "BrokerRejected";
	}
	return "UnknownSegmentDecision";
}

struct SegmentResult {
	SegmentDecision decision = SegmentDecision::RecordingOnly;
	uint64_t        template_id = 0; // matched template (0 = none)
	size_t          op_count = 0;
	size_t          native_ops = 0; // ops whose hooks ran (== op_count iff NativeExecuted)
	uint64_t        submit_serial = 0;
};

struct FrameResult {
	std::vector<SegmentResult> segments;
	size_t                     native_segments = 0;
	size_t                     translated_segments = 0;
	uint64_t                   native_draws = 0;      // Draw+DrawIndexed+MeshReadback natives
	uint64_t                   native_dispatches = 0; // Compute*+MeshDispatch natives
	uint64_t                   translated_draws = 0;      // same split for caller-translated ops
	uint64_t                   translated_dispatches = 0; // (PM4-counter wiring counts)
	[[nodiscard]] bool         any_native() const noexcept { return native_segments != 0; }
};

struct RenderGraphExecuteOptions {
	// Current template key for broker-template validation; when null the
	// template's own key is used (bindings still validated live).
	const TemplateKey* current_template_key = nullptr;
	bool               allow_native_replay = true; // false = shadow/record-only
};

// Process-lifetime pass-coverage accounting (own counters; the
// CommandScheduler PM4 integration point is documented in
// RENDER_GRAPH.md — the graph must not include renderer headers).
struct RenderGraphCounters {
	uint64_t windows_total = 0;
	uint64_t windows_native = 0;    // ticks with >=1 natively executed segment
	uint64_t segments_total = 0;
	uint64_t segments_native = 0;
	uint64_t passes_native = 0;     // ops executed natively
	uint64_t passes_translated = 0; // ops the caller must run via the frozen path
	uint64_t ops_recorded = 0;
	uint64_t templates_matched = 0;          // structural matches (incl. shadow)
	uint64_t templates_validation_failed = 0;
	uint64_t hooks_missing = 0;
	uint64_t hooks_failed = 0;
	uint64_t broker_attach_failures = 0;
	uint64_t broker_acquire_failures = 0;
	uint64_t ranges_unresolved = 0;
	uint64_t submit_boundaries = 0;
	uint64_t native_by_kind[kPassKindCount] = {};
	uint64_t translated_by_kind[kPassKindCount] = {};
	[[nodiscard]] double native_pass_pct() const noexcept {
		const uint64_t total = passes_native + passes_translated;
		return total == 0 ? 0.0 : 100.0 * static_cast<double>(passes_native) / static_cast<double>(total);
	}
};

[[nodiscard]] std::string FormatRenderGraphCounters(const RenderGraphCounters& counters);

class RenderGraph {
public:
	// `broker` is non-owning and may be null (GPU-free tests, record-only
	// shadow use). When non-null it must outlive the graph.
	explicit RenderGraph(ResourceBroker* broker = nullptr);
	RenderGraph(const RenderGraph&) = delete;
	RenderGraph& operator=(const RenderGraph&) = delete;

	void SetBroker(ResourceBroker* broker) noexcept { broker_ = broker; }
	[[nodiscard]] ResourceBroker* broker() noexcept { return broker_; }
	// Enable override: -1 = follow env, 0 = force off, 1 = force on.
	void SetEnabledOverride(int override_value) noexcept { enabled_override_ = override_value; }
	[[nodiscard]] bool enabled() const noexcept;
	void SetNativeReplayEnabled(bool allow) noexcept { allow_native_replay_ = allow; }

	// Guest-range -> backing_id resolver (integrator supplies the real
	// MemoryTracker/buffer-cache mapping; 0 = unresolved).
	using ResolveFn = uint64_t (*)(void* ctx, const ResourceRange& range);
	void SetResourceResolver(ResolveFn fn, void* ctx) noexcept {
		resolve_fn_ = fn;
		resolve_ctx_ = ctx;
	}

	void RegisterTemplate(PassTemplate tmpl);
	[[nodiscard]] size_t template_count() const noexcept { return templates_.size(); }

	// Handle-cache introspection/seeding. The broker exposes no
	// backing_id -> handle query, so an integrator that Attach()es
	// resources itself must PrimeHandleCache() with the handles it got
	// (or read them back here after the graph attached them) before
	// pinning them into a PassTemplate::broker_template. Resolution
	// cache only — the broker stays the owner of generations/tokens.
	[[nodiscard]] std::optional<ResourceHandle> CachedHandle(uint64_t backing_id) const;
	void PrimeHandleCache(uint64_t backing_id, ResourceHandle handle);

	// --- Builder (recorder-seam target; single producer thread, mutex-guarded)
	void     BeginTick(uint64_t tick, uint64_t flip_serial);
	PassId   NoteOp(const PassNodeDesc& desc); // invalid PassId when disabled
	void     NoteSubmitBoundary(uint64_t submit_serial);
	// Closes the window, matches+optionally executes each segment, clears
	// stored nodes, returns per-segment decisions for the caller (which
	// runs translated ops and calls CommandScheduler::Note* — see doc).
	FrameResult EndTick(uint64_t flip_serial, const RenderGraphExecuteOptions& options = {});

	PassId AddPass(PassNode node); // direct form; stamps from the open window

	[[nodiscard]] RenderGraphCounters Snapshot() const noexcept;
	[[nodiscard]] size_t pending_op_count() const;

private:
	struct Segment {
		std::vector<PassNode> nodes;
		uint64_t              submit_serial = 0;
		bool                  closed = false;
	};
	[[nodiscard]] bool MatchSegment(const Segment& segment, const PassTemplate*& matched) const;
	// Resolves+attaches broker handles for one node's ranges into
	// `handles` (inputs then outputs). False = broker rejection.
	bool ResolveNodeHandles(PassNode& node, std::vector<ResourceHandle>& handles);
	bool ExecuteSegmentNative(Segment& segment, const PassTemplate& tmpl, const RenderGraphExecuteOptions& options,
	                          SegmentResult& result);

	ResourceBroker* broker_;
	ResolveFn       resolve_fn_ = nullptr;
	void*           resolve_ctx_ = nullptr;
	int             enabled_override_ = -1;
	bool            allow_native_replay_ = true;

	mutable std::mutex              mutex_;
	std::vector<PassTemplate>       templates_;
	std::vector<Segment>            segments_;
	uint64_t                        current_tick_ = 0;
	uint64_t                        current_flip_ = 0;
	uint64_t                        next_pass_id_ = 1;
	std::unordered_map<uint64_t, ResourceHandle> handle_cache_; // backing_id -> handle (resolution cache only)
	// Counters are atomics so Snapshot() stays noexcept/lock-free-ish.
	struct CounterSet {
		std::atomic<uint64_t> windows_total{0}, windows_native{0}, segments_total{0}, segments_native{0};
		std::atomic<uint64_t> passes_native{0}, passes_translated{0}, ops_recorded{0};
		std::atomic<uint64_t> templates_matched{0}, templates_validation_failed{0};
		std::atomic<uint64_t> hooks_missing{0}, hooks_failed{0};
		std::atomic<uint64_t> broker_attach_failures{0}, broker_acquire_failures{0}, ranges_unresolved{0};
		std::atomic<uint64_t> submit_boundaries{0};
		std::atomic<uint64_t> native_by_kind[kPassKindCount]{};
		std::atomic<uint64_t> translated_by_kind[kPassKindCount]{};
	} counters_;
};

// Env gates (pure-value helper is unit-testable without touching environ).
[[nodiscard]] bool RenderGraphEnvValueEnabled(const char* value) noexcept;
[[nodiscard]] bool RenderGraphEnabledFromEnv() noexcept;

// --- Recorder seam (the minimal callback registration API) ----------------
// Main wires ONE seam at init (e.g. in RenderContext construction):
//   static RenderGraph graph(&broker);
//   RegisterRenderGraphRecorderSeam(MakeRenderGraphRecorderSeam(&graph));
// Emit sites then call NotifyRenderGraphOp(desc) (a no-op when no seam is
// registered — the default and the env-off behaviour) at the breadcrumb /
// recording choke points listed in RENDER_GRAPH.md §5.
struct RenderGraphSeam {
	void* ctx = nullptr;
	void (*on_op)(void* ctx, const PassNodeDesc& desc) = nullptr;
	void (*on_submit)(void* ctx, uint64_t tick, uint64_t submit_serial) = nullptr;
	void (*on_tick)(void* ctx, uint64_t tick, uint64_t flip_serial) = nullptr;
};
bool RegisterRenderGraphRecorderSeam(RenderGraphSeam seam); // false if a seam was already registered (kept)
[[nodiscard]] RenderGraphSeam MakeRenderGraphRecorderSeam(RenderGraph* graph) noexcept;
[[nodiscard]] bool RenderGraphSeamRegistered() noexcept;
void NotifyRenderGraphOp(const PassNodeDesc& desc) noexcept;
void NotifyRenderGraphSubmit(uint64_t tick, uint64_t submit_serial) noexcept;
void NotifyRenderGraphTickBegin(uint64_t tick, uint64_t flip_serial) noexcept;

} // namespace Libs::Graphics::NativeBackend
