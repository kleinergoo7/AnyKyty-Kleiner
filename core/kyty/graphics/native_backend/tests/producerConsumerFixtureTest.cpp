// FIXTURE-ORDER: reusable HOST-ONLY regression fixture for the two blocker
// classes documented in audit-20261212/05-blockers.md §5.3-§5.7:
//   (A) Producer/consumer ordering + guest-visible label completion.
//   (B) Unavailable-pipeline deferral (compile storms, §5.6; skipped-producer
//       causality, §5.7) with bounded queue / backpressure.
//
// No game, no GPU, no Vulkan: a deterministic discrete-event model (integer
// ticks, op queue, label store, pipeline-ready set) mirrors the documented
// host semantics:
//   * LABEL-PARK (graphicsRun.cpp ParkResumeReady): a parked submission's
//     queue front resumes only when its wait predicate actually passes;
//     only the front of a queue can unblock, never a later submit behind it.
//   * RELEASE_MEM is the only legitimate guest-visible completion signal,
//     and it is emitted after (never before) the releasing op finishes.
//     §5.5 runs 6800/6801: the label trace stops while builder serials
//     continue -> RELEASE_MEM never emitted (submit-loss). A guest wait
//     that nevertheless passes is a FABRICATED completion and must be
//     flagged, never trusted.
//   * §5.6 compile storms: thousands of unavailable pipelines arrive in one
//     tick. The op must be DEFERRED (queued, bounded). It must never be
//     skipped-as-executed, and later independent guest work may proceed
//     while dependent guest work parks (guest causality, §5.7 6796/6806).
//
// Contract rules encoded by the independent checker (Validate):
//   C1 Producer-before-consumer: a consumer may start only at/after its
//      producer's proven execution-completion tick (not submission).
//   C2 Label-after-execution: RELEASE_MEM release_tick >= writer completion
//      tick; a guest label pass requires release_emitted && writer already
//      completed at pass time. Pass-without-release (6800/6801 shape) and
//      pass-before-completion are violations.
//   C3 Deferred-not-skipped: an op whose pipeline is unavailable is queued
//      (or rejected with explicit backpressure), never executed, never
//      fake-completed, never labelled complete. It executes at most once,
//      exactly once after its pipeline becomes ready and it is (re)submitted.
//   C4 Guest causality: dependent guest work runs only after proven
//      completion / real label release; independent guest work is not
//      blocked by a deferred/parked op.
//   C5 Queue bounds: deferred occupancy never exceeds capacity
//      (high-water mark checked); overflow is explicit backpressure to the
//      caller (retryable), never silent drop-as-executed.
//   C6 Per-queue front parking (LABEL-PARK mirror): while a queue front's
//      gate label has not really passed, neither it nor ops behind it in
//      the same queue start; other queues proceed.
//
// A deliberately NAIVE engine variant (label/completion signalled at
// submission, consumer released on producer submission, unavailable
// pipeline skipped-as-executed, gate ignored) is exercised alongside the
// correct engine. The fixture PASSES only if the correct engine is clean
// AND the checker flags every expected naive violation class; that is what
// proves the fixture can catch regressions of (A) and (B).
//
// The whole file is guarded by
// NATIVE_BACKEND_PRODUCER_CONSUMER_FIXTURE_TEST_MAIN because core/kyty
// globs graphics/**/*.cpp into kyty_gpu; the standalone tests target
// defines the macro, so this TU is empty in the GPU build.
//
// Direct compile (equivalent to the CMake target below):
//   g++ -std=c++20 -Wall -Wextra \
//     -DNATIVE_BACKEND_PRODUCER_CONSUMER_FIXTURE_TEST_MAIN=1 \
//     core/kyty/graphics/native_backend/tests/producerConsumerFixtureTest.cpp \
//     -o /tmp/producerConsumerFixtureTest && /tmp/producerConsumerFixtureTest
//
// =============================================================================
// BEGIN FIXTURE-ORDER REGISTRATION
// add_executable(native_backend_producer_consumer_fixture_tests
//     producerConsumerFixtureTest.cpp)
// target_compile_definitions(native_backend_producer_consumer_fixture_tests PRIVATE NATIVE_BACKEND_PRODUCER_CONSUMER_FIXTURE_TEST_MAIN=1)
// target_compile_features(native_backend_producer_consumer_fixture_tests PRIVATE cxx_std_20)
// add_test(NAME native_backend_producer_consumer_fixture COMMAND native_backend_producer_consumer_fixture_tests)
// set_tests_properties(native_backend_producer_consumer_fixture PROPERTIES
//     PASS_REGULAR_EXPRESSION "native_backend_producer_consumer_fixture: ok"
//     FAIL_REGULAR_EXPRESSION "FAILED")
// END FIXTURE-ORDER REGISTRATION
// FIXTURE-STALE agent: append the block between the BEGIN/END markers
// verbatim at EOF of tests/CMakeLists.txt. Do not add it from this file.
// =============================================================================

#ifdef NATIVE_BACKEND_PRODUCER_CONSUMER_FIXTURE_TEST_MAIN

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Reporting (existing harness conventions: per-check FAIL line on stderr,
// final "<name>: ok (N checks, M failures)" line on stdout; exit 1 on any
// real check failure). Naive-engine violations are EXPECTED detections and
// are reported as "caught:" lines, never as check failures.
// ---------------------------------------------------------------------------
int g_checks = 0;
int g_failures = 0;
int g_naive_ordering_caught = 0;
int g_naive_label_caught = 0;
int g_naive_skip_caught = 0;
int g_naive_fabricated_caught = 0;

void Check(bool condition, const char* what) {
	g_checks += 1;
	if (!condition) {
		g_failures += 1;
		std::fprintf(stderr, "native_backend_producer_consumer_fixture: FAIL: %s\n", what);
	}
}

void NoteCaught(const char* what) {
	std::printf("[fixture-order] naive variant caught: %s\n", what);
}

// ---------------------------------------------------------------------------
// Model types
// ---------------------------------------------------------------------------
enum class SubmitOutcome {
	AcceptedReady,      // entered the ready queue
	AcceptedDeferred,   // pipeline unavailable: queued, bounded
	RejectedBackpressure, // deferred queue full: caller must retry later
	NaiveFakeCompleted, // naive only: skipped-as-executed, never ran
};

enum class ViolationCode {
	ProducerConsumerOrder, // C1
	LabelBeforeExecution,  // C2 (release tick precedes writer completion)
	FabricatedCompletion,  // C2 (pass/label without emitted release or without execution)
	SkippedAsExecuted,     // C3 (fake-complete, or executed without its pipeline)
	GuestCausality,        // C4
	GateBypass,            // C6
	DuplicateExecution,    // C3 (started more than once)
	DeferredOverflow,      // C5
};

const char* ToString(ViolationCode code) {
	switch (code) {
		case ViolationCode::ProducerConsumerOrder: return "ProducerConsumerOrder";
		case ViolationCode::LabelBeforeExecution: return "LabelBeforeExecution";
		case ViolationCode::FabricatedCompletion: return "FabricatedCompletion";
		case ViolationCode::SkippedAsExecuted: return "SkippedAsExecuted";
		case ViolationCode::GuestCausality: return "GuestCausality";
		case ViolationCode::GateBypass: return "GateBypass";
		case ViolationCode::DuplicateExecution: return "DuplicateExecution";
		case ViolationCode::DeferredOverflow: return "DeferredOverflow";
	}
	return "?";
}

struct Violation {
	ViolationCode code;
	int op_id = -1;
	uint64_t addr = 0;
	std::string detail;
};

struct OpSpec {
	int id = -1;
	const char* name = "";
	int pipeline = -1; // -1: no pipeline required (always ready)
	std::vector<int> deps; // producer op ids that must be proven complete
	int queue = 0; // per-queue front-parking domain (LABEL-PARK mirror)
	uint64_t label_addr = 0; // 0: op writes no guest-visible label
	uint64_t label_value = 1;
	int duration = 0; // ticks from start to proven completion
	uint64_t gate_label = 0; // 0: no gate; else this label must really pass first
	bool drop_release = false; // fault injection: RELEASE_MEM lost (6800/6801)
};

struct OpState {
	OpSpec spec;
	uint64_t seq = 0; // global submission order (accepted ops only)
	bool deferred = false; // pipeline unavailable, occupying deferred capacity
	bool started = false;
	bool real_completed = false; // proven by actual execution finishing
	uint64_t started_tick = 0;
	uint64_t completed_tick = 0;
	bool fake_completed = false; // naive only: completion claimed, never executed
	uint64_t fake_completed_tick = 0;
};

struct ExecutionRecord {
	int op_id = -1;
	uint64_t started_tick = 0;
	bool has_completed = false;
	uint64_t completed_tick = 0;
	bool pipeline_ready_at_start = true;
	bool gate_passed_at_start = true;
};

struct LabelRecord {
	uint64_t addr = 0;
	uint64_t value = 0;
	int writer_op = -1;
	uint64_t release_tick = 0;
	bool release_emitted = false; // a RELEASE_MEM packet was actually emitted
	bool written = false;
};

// Snapshot taken at the instant a guest wait passes. The checker trusts
// only these snapshots plus execution records, not the engine's own claim.
struct LabelPassRecord {
	uint64_t addr = 0;
	uint64_t expected = 0;
	uint64_t pass_tick = 0;
	int writer_op = -1;
	bool release_emitted_at_pass = false;
	bool has_writer_completed_at_pass = false;
	uint64_t writer_completed_at_pass = 0;
};

struct GuestRunRecord {
	std::string name;
	uint64_t tick = 0;
	int requires_op = -1;
	uint64_t requires_label = 0;
	bool ran = false;
};

// ---------------------------------------------------------------------------
// Sim: the discrete-event host model. naive_=true selects the deliberately
// wrong engine; false selects the contract engine.
// ---------------------------------------------------------------------------
struct Sim {
	bool naive;
	size_t deferred_capacity;
	uint64_t now = 0;
	uint64_t next_seq = 0;
	uint64_t submit_tick_counter = 0; // accepted submissions (diagnostics)

	std::unordered_set<int> pipelines_ready;
	std::vector<OpState> ops; // accepted ops (incl. naive fake-completed)
	std::unordered_map<int, size_t> op_index;
	std::unordered_set<int> submitted_ids; // naive guest-proof basis (submission only)
	std::vector<ExecutionRecord> executions;
	std::unordered_map<uint64_t, LabelRecord> labels;
	std::vector<LabelPassRecord> label_passes;
	std::vector<GuestRunRecord> guest_runs;
	size_t deferred_high_water = 0;

	struct Running {
		int op_id;
		size_t execution_index;
		uint64_t finish_tick;
	};
	// Contract engine: at most one entry (single execute thread). Naive
	// engine: concurrent lanes, which is how a consumer released on mere
	// producer submission can start before the producer finishes.
	std::vector<Running> running_list;

	Sim(bool naive_mode, size_t capacity) : naive(naive_mode), deferred_capacity(capacity) {}

	[[nodiscard]] bool PipelineReady(int pipeline) const {
		return pipeline < 0 || pipelines_ready.count(pipeline) != 0;
	}
	void SetPipelineReady(int pipeline, bool ready = true) {
		if (ready) {
			pipelines_ready.insert(pipeline);
		} else {
			pipelines_ready.erase(pipeline);
		}
	}

	[[nodiscard]] const OpState* FindOp(int id) const {
		const auto it = op_index.find(id);
		return it == op_index.end() ? nullptr : &ops[it->second];
	}
	OpState* FindOp(int id) {
		const auto it = op_index.find(id);
		return it == op_index.end() ? nullptr : &ops[it->second];
	}

	[[nodiscard]] size_t DeferredCount() const {
		size_t n = 0;
		for (const OpState& op : ops) {
			if (op.deferred && !op.started) n += 1;
		}
		return n;
	}

	[[nodiscard]] const LabelRecord* FindLabel(uint64_t addr) const {
		const auto it = labels.find(addr);
		return it == labels.end() ? nullptr : &it->second;
	}
	[[nodiscard]] uint64_t LabelValue(uint64_t addr) const {
		const LabelRecord* label = FindLabel(addr);
		return label == nullptr ? 0 : label->value;
	}

	// A label is a REAL pass only if RELEASE_MEM was emitted at/after the
	// writer's proven completion. Used for gates and guest causality.
	[[nodiscard]] bool LabelRealPassed(uint64_t addr) const {
		const LabelRecord* label = FindLabel(addr);
		if (label == nullptr || !label->written || !label->release_emitted || label->writer_op < 0) return false;
		const OpState* writer = FindOp(label->writer_op);
		return writer != nullptr && writer->real_completed && label->release_tick >= writer->completed_tick;
	}

	void WriteLabel(uint64_t addr, uint64_t value, int writer_op, bool release_emitted, uint64_t tick) {
		LabelRecord& label = labels[addr];
		label.addr = addr;
		label.value = value;
		label.writer_op = writer_op;
		label.release_tick = tick;
		label.release_emitted = release_emitted;
		label.written = true;
	}

	// Fault injection for the 6800/6801 shape: a label value becomes visible
	// to the guest although no RELEASE_MEM was ever emitted for it (e.g. a
	// false exec-seq pass). Only the naive/false-pass scenarios call this.
	void InjectFabricatedLabel(uint64_t addr, uint64_t value, int writer_op) {
		WriteLabel(addr, value, writer_op, /*release_emitted=*/false, now);
	}

	SubmitOutcome Submit(const OpSpec& spec) {
		OpState state;
		state.spec = spec;
		state.seq = next_seq;

		if (naive) {
			// Naive (B): unavailable pipeline -> skipped-as-executed.
			if (!PipelineReady(spec.pipeline)) {
				state.fake_completed = true;
				state.fake_completed_tick = now;
				op_index[spec.id] = ops.size();
				ops.push_back(std::move(state));
				submitted_ids.insert(spec.id);
				submit_tick_counter += 1;
				next_seq += 1;
				if (spec.label_addr != 0) WriteLabel(spec.label_addr, spec.label_value, spec.id, true, now);
				return SubmitOutcome::NaiveFakeCompleted;
			}
			// Naive (A): guest-visible completion signalled at submission.
			op_index[spec.id] = ops.size();
			ops.push_back(std::move(state));
			submitted_ids.insert(spec.id);
			submit_tick_counter += 1;
			next_seq += 1;
			if (spec.label_addr != 0) WriteLabel(spec.label_addr, spec.label_value, spec.id, true, now);
			return SubmitOutcome::AcceptedReady;
		}

		// Contract engine.
		if (!PipelineReady(spec.pipeline)) {
			if (DeferredCount() >= deferred_capacity) {
				// C5 backpressure: NOT queued, NOT executed, NOT complete.
				// The caller retains the spec and may retry after a drain.
				return SubmitOutcome::RejectedBackpressure;
			}
			state.deferred = true;
			op_index[spec.id] = ops.size();
			ops.push_back(std::move(state));
			submit_tick_counter += 1;
			next_seq += 1;
			const size_t depth = DeferredCount();
			if (depth > deferred_high_water) deferred_high_water = depth;
			return SubmitOutcome::AcceptedDeferred;
		}
		op_index[spec.id] = ops.size();
		ops.push_back(std::move(state));
		submitted_ids.insert(spec.id);
		submit_tick_counter += 1;
		next_seq += 1;
		return SubmitOutcome::AcceptedReady;
	}

	// Emit a (delayed) RELEASE_MEM for an op that really completed. This is
	// the recovery path after a dropped release; calling it for an
	// incomplete op is exactly the fabrication the checker flags.
	bool EmitRelease(int op_id) {
		OpState* op = FindOp(op_id);
		if (op == nullptr || !op->real_completed || op->spec.label_addr == 0) return false;
		WriteLabel(op->spec.label_addr, op->spec.label_value, op_id, true, now);
		return true;
	}

	void PromoteDeferred() {
		for (OpState& op : ops) {
			if (op.deferred && !op.started && PipelineReady(op.spec.pipeline)) op.deferred = false;
		}
	}

	[[nodiscard]] bool DepsSatisfied(const OpState& op) const {
		for (int dep : op.spec.deps) {
			if (naive) {
				// Naive (A): producer SUBMITTED is treated as proof.
				if (submitted_ids.count(dep) == 0) return false;
			} else {
				// C1: producer must be proven complete by execution.
				const OpState* producer = FindOp(dep);
				if (producer == nullptr || !producer->real_completed) return false;
			}
		}
		return true;
	}

	// Per-queue front rule (C6): no earlier unstarted op in the same queue.
	[[nodiscard]] bool IsQueueFront(const OpState& op) const {
		for (const OpState& other : ops) {
			if (other.seq >= op.seq) break;
			if (other.spec.queue == op.spec.queue && !other.started && !other.fake_completed) return false;
		}
		return true;
	}

	OpState* FindStartable() {
		for (OpState& op : ops) { // vector order == submission seq order
			if (op.started || op.fake_completed) continue;
			if (!PipelineReady(op.spec.pipeline)) continue;
			if (!IsQueueFront(op)) continue;
			if (!DepsSatisfied(op)) continue;
			if (!naive && op.spec.gate_label != 0 && !LabelRealPassed(op.spec.gate_label)) continue;
			return &op;
		}
		return nullptr;
	}

	void CompleteAt(size_t running_index) {
		const Running entry = running_list[running_index];
		running_list.erase(running_list.begin() + static_cast<std::ptrdiff_t>(running_index));
		OpState* op = FindOp(entry.op_id);
		ExecutionRecord& record = executions[entry.execution_index];
		op->real_completed = true;
		op->completed_tick = now;
		record.has_completed = true;
		record.completed_tick = now;
		const bool drop = op->spec.drop_release;
		const uint64_t label_addr = op->spec.label_addr;
		const uint64_t label_value = op->spec.label_value;
		const int id = op->spec.id;
		if (!naive && label_addr != 0 && !drop) {
			// C2: RELEASE_MEM emitted only now, after execution finished.
			WriteLabel(label_addr, label_value, id, true, now);
		}
	}

	void StartOp(OpState& op) {
		op.started = true;
		op.started_tick = now;
		ExecutionRecord record;
		record.op_id = op.spec.id;
		record.started_tick = now;
		record.pipeline_ready_at_start = PipelineReady(op.spec.pipeline);
		record.gate_passed_at_start =
		    op.spec.gate_label == 0 || LabelRealPassed(op.spec.gate_label);
		running_list.push_back(Running{op.spec.id, executions.size(), now + static_cast<uint64_t>(op.spec.duration)});
		executions.push_back(record);
	}

	void Tick() {
		now += 1;
		PromoteDeferred();
		for (size_t i = 0; i < running_list.size();) {
			if (now >= running_list[i].finish_tick) {
				CompleteAt(i); // erases entry i; do not advance
			} else {
				i += 1;
			}
		}
		for (;;) {
			if (!naive && !running_list.empty()) break; // single execute thread
			OpState* candidate = FindStartable();
			if (candidate == nullptr) break;
			const int duration = candidate->spec.duration;
			StartOp(*candidate);
			if (duration == 0) {
				CompleteAt(running_list.size() - 1); // same-tick chain completion
				continue;
			}
			if (!naive) break;
			// Naive engine: keep starting further lanes in the same tick.
		}
	}

	// Tick until a full tick changes no execution state (bounded).
	void Drain(uint64_t max_ticks = 100000) {
		for (uint64_t i = 0; i < max_ticks; ++i) {
			const size_t starts = executions.size();
			size_t completions = 0;
			for (const OpState& op : ops) {
				if (op.real_completed) completions += 1;
			}
			const size_t deferred = DeferredCount();
			Tick();
			size_t completions_after = 0;
			for (const OpState& op : ops) {
				if (op.real_completed) completions_after += 1;
			}
			// Stop only when a tick changed nothing AND nothing is running:
			// an idle tick mid-execution (finish tick not yet reached) must
			// not terminate the drain.
			if (executions.size() == starts && completions_after == completions &&
			    DeferredCount() == deferred && running_list.empty()) {
				break;
			}
		}
	}

	// Guest WAIT_REG_MEM-style wait. Parks (returns false, records nothing)
	// unless the observed label value reaches the expected value. A pass is
	// snapshotted with the facts the checker needs (C2).
	bool GuestWaitLabel(uint64_t addr, uint64_t expected) {
		const LabelRecord* label = FindLabel(addr);
		if (label == nullptr || !label->written || label->value < expected) return false;
		LabelPassRecord pass;
		pass.addr = addr;
		pass.expected = expected;
		pass.pass_tick = now;
		pass.writer_op = label->writer_op;
		pass.release_emitted_at_pass = label->release_emitted;
		if (label->writer_op >= 0) {
			const OpState* writer = FindOp(label->writer_op);
			if (writer != nullptr && writer->real_completed) {
				pass.has_writer_completed_at_pass = true;
				pass.writer_completed_at_pass = writer->completed_tick;
			}
		}
		label_passes.push_back(pass);
		return true;
	}

	// Guest CPU work. Contract: dependent work runs only on proven
	// completion / real label release; independent work always may run.
	// Naive: submission (or any visible label value) is treated as proof.
	bool RunGuestTask(const char* name, int requires_op = -1, uint64_t requires_label = 0) {
		bool ran = false;
		if (naive) {
			ran = true;
			if (requires_op >= 0 && submitted_ids.count(requires_op) == 0) ran = false;
			if (requires_label != 0 && LabelValue(requires_label) == 0) ran = false;
		} else {
			ran = true;
			if (requires_op >= 0) {
				const OpState* op = FindOp(requires_op);
				if (op == nullptr || !op->real_completed || op->completed_tick > now) ran = false;
			}
			if (requires_label != 0 && !LabelRealPassed(requires_label)) ran = false;
		}
		guest_runs.push_back(GuestRunRecord{std::string(name), now, requires_op, requires_label, ran});
		return ran;
	}

	[[nodiscard]] int StartCount(int op_id) const {
		int n = 0;
		for (const ExecutionRecord& record : executions) {
			if (record.op_id == op_id) n += 1;
		}
		return n;
	}
};

// ---------------------------------------------------------------------------
// Independent checker: re-derives every contract rule from the recorded
// executions, label snapshots and guest runs. Returns ALL violations;
// correct-engine scenarios must produce an empty list.
// ---------------------------------------------------------------------------
std::vector<Violation> Validate(const Sim& sim) {
	std::vector<Violation> violations;
	const auto add = [&](ViolationCode code, int op_id, uint64_t addr, const char* detail) {
		violations.push_back(Violation{code, op_id, addr, detail});
	};

	for (const OpState& op : sim.ops) {
		if (op.fake_completed && !op.real_completed) {
			add(ViolationCode::SkippedAsExecuted, op.spec.id, op.spec.label_addr,
			    "completion claimed without execution (skipped-as-executed)");
		}
	}

	std::unordered_map<int, int> starts;
	for (const ExecutionRecord& record : sim.executions) {
		starts[record.op_id] += 1;
		const OpState* op = sim.FindOp(record.op_id);
		if (op == nullptr) continue;
		if (!record.pipeline_ready_at_start) {
			add(ViolationCode::SkippedAsExecuted, record.op_id, 0,
			    "executed while its pipeline was unavailable");
		}
		if (op->spec.gate_label != 0 && !record.gate_passed_at_start) {
			add(ViolationCode::GateBypass, record.op_id, op->spec.gate_label,
			    "started behind an unsatisfied gate label (queue front parked)");
		}
		for (int dep : op->spec.deps) {
			const OpState* producer = sim.FindOp(dep);
			if (producer == nullptr || !producer->real_completed ||
			    producer->completed_tick > record.started_tick) {
				add(ViolationCode::ProducerConsumerOrder, record.op_id, 0,
				    "consumer started before producer execution completion was proven");
			}
		}
	}
	for (const auto& [op_id, count] : starts) {
		if (count > 1) add(ViolationCode::DuplicateExecution, op_id, 0, "op executed more than once");
	}

	for (const auto& [addr, label] : sim.labels) {
		if (!label.written || label.value == 0) continue;
		const OpState* writer = label.writer_op >= 0 ? sim.FindOp(label.writer_op) : nullptr;
		if (!label.release_emitted) {
			add(ViolationCode::FabricatedCompletion, label.writer_op, addr,
			    "label visible although RELEASE_MEM was never emitted (6800/6801 shape)");
		} else if (writer == nullptr || !writer->real_completed) {
			add(ViolationCode::FabricatedCompletion, label.writer_op, addr,
			    "label written by an op that never executed to completion");
		} else if (label.release_tick < writer->completed_tick) {
			add(ViolationCode::LabelBeforeExecution, label.writer_op, addr,
			    "RELEASE_MEM emitted before writer execution completed");
		}
	}

	for (const LabelPassRecord& pass : sim.label_passes) {
		if (!pass.release_emitted_at_pass || !pass.has_writer_completed_at_pass) {
			add(ViolationCode::FabricatedCompletion, pass.writer_op, pass.addr,
			    "guest label wait passed without emitted release / proven writer completion");
		} else if (pass.writer_completed_at_pass > pass.pass_tick) {
			add(ViolationCode::LabelBeforeExecution, pass.writer_op, pass.addr,
			    "guest label wait passed before writer completed");
		}
	}

	for (const GuestRunRecord& run : sim.guest_runs) {
		if (!run.ran) continue; // parked guest work is correct, not a violation
		bool causal = true;
		if (run.requires_op >= 0) {
			const OpState* op = sim.FindOp(run.requires_op);
			if (op == nullptr || !op->real_completed || op->completed_tick > run.tick) causal = false;
		}
		if (run.requires_label != 0) {
			const LabelRecord* label = sim.FindLabel(run.requires_label);
			bool label_ok = false;
			if (label != nullptr && label->written && label->release_emitted && label->writer_op >= 0) {
				const OpState* writer = sim.FindOp(label->writer_op);
				label_ok = writer != nullptr && writer->real_completed &&
				           writer->completed_tick <= run.tick && label->release_tick >= writer->completed_tick &&
				           label->release_tick <= run.tick;
			}
			if (!label_ok) causal = false;
		}
		if (!causal) {
			add(ViolationCode::GuestCausality, run.requires_op, run.requires_label,
			    "dependent guest work ran without proven producer completion");
		}
	}

	if (sim.deferred_high_water > sim.deferred_capacity) {
		add(ViolationCode::DeferredOverflow, -1, 0, "deferred queue exceeded its capacity");
	}
	return violations;
}

bool HasViolation(const std::vector<Violation>& violations, ViolationCode code) {
	for (const Violation& v : violations) {
		if (v.code == code) return true;
	}
	return false;
}

int CountViolation(const std::vector<Violation>& violations, ViolationCode code) {
	int n = 0;
	for (const Violation& v : violations) {
		if (v.code == code) n += 1;
	}
	return n;
}

// ===========================================================================
// Cases. Each uses fresh Sim instances; ids/labels are case-local.
// ===========================================================================

// (A) correct chain: consumer starts only after proven producer completion;
// label is emitted after execution; guest dependent work follows proof.
void CaseCorrectChain() {
	Sim sim(/*naive_mode=*/false, /*capacity=*/8);
	const uint64_t label = 0x1000;
	Check(sim.Submit(OpSpec{1, "producer", -1, {}, 0, label, 1, 3, 0, false}) == SubmitOutcome::AcceptedReady,
	      "chain: producer accepted");
	Check(sim.Submit(OpSpec{2, "consumer", -1, {1}, 0, 0, 1, 1, 0, false}) == SubmitOutcome::AcceptedReady,
	      "chain: consumer accepted");
	Check(!sim.GuestWaitLabel(label, 1), "chain: guest wait parks before producer runs");
	sim.Drain();
	const OpState* producer = sim.FindOp(1);
	const OpState* consumer = sim.FindOp(2);
	Check(producer != nullptr && producer->real_completed, "chain: producer really completed");
	Check(consumer != nullptr && consumer->started, "chain: consumer started");
	if (producer != nullptr && consumer != nullptr) {
		Check(consumer->started_tick >= producer->completed_tick,
		      "chain: consumer start >= producer completion (C1)");
	}
	const LabelRecord* record = sim.FindLabel(label);
	Check(record != nullptr && record->release_emitted, "chain: RELEASE_MEM emitted");
	if (record != nullptr && producer != nullptr) {
		Check(record->release_tick >= producer->completed_tick, "chain: release follows execution (C2)");
	}
	Check(sim.GuestWaitLabel(label, 1), "chain: guest wait passes after real release");
	Check(sim.RunGuestTask("guest-after-consumer", /*requires_op=*/2), "chain: dependent guest work runs after proof");
	Check(Validate(sim).empty(), "chain: checker clean on correct engine");
}

// (A) label timing in isolation: parks at every tick before completion.
void CaseLabelTiming() {
	Sim sim(false, 8);
	const uint64_t label = 0x1100;
	Check(sim.Submit(OpSpec{1, "slow-producer", -1, {}, 0, label, 7, 5, 0, false}) == SubmitOutcome::AcceptedReady,
	      "label-timing: producer accepted");
	for (int i = 0; i < 5; ++i) {
		sim.Tick();
		Check(!sim.GuestWaitLabel(label, 7), "label-timing: guest wait parks before completion (C2)");
	}
	sim.Drain();
	const OpState* producer = sim.FindOp(1);
	Check(producer != nullptr && producer->real_completed, "label-timing: producer completed");
	Check(sim.GuestWaitLabel(label, 7), "label-timing: guest wait passes after release");
	Check(!sim.label_passes.empty() && producer != nullptr &&
	          sim.label_passes.back().pass_tick >= producer->completed_tick,
	      "label-timing: pass tick >= completion tick");
	Check(Validate(sim).empty(), "label-timing: checker clean");
}

// (A) 6800/6801 shape, correct engine: producer executes but RELEASE_MEM is
// lost. The guest wait must PARK (never pass), dependent guest work parks,
// independent guest work proceeds; a delayed release then unblocks legally.
void CaseDroppedRelease6800Correct() {
	Sim sim(false, 8);
	const uint64_t label = 0x1004278d60ULL; // run-6800 slot shape
	Check(sim.Submit(OpSpec{1, "producer-6800", -1, {}, 0, label, 0x1181, 2, 0, /*drop_release=*/true}) ==
	          SubmitOutcome::AcceptedReady,
	      "6800-correct: producer accepted");
	sim.Drain();
	const OpState* producer = sim.FindOp(1);
	Check(producer != nullptr && producer->real_completed, "6800-correct: producer executed to completion");
	Check(sim.LabelValue(label) == 0, "6800-correct: lost RELEASE_MEM leaves label unwritten");
	const LabelRecord* record = sim.FindLabel(label);
	Check(record == nullptr || !record->release_emitted, "6800-correct: release provably never emitted");
	Check(!sim.GuestWaitLabel(label, 0x1181), "6800-correct: guest wait parks, never fabricated-pass");
	Check(!sim.RunGuestTask("guest-dependent", -1, label), "6800-correct: dependent guest work parks");
	Check(sim.RunGuestTask("guest-independent"), "6800-correct: independent guest work proceeds (C4)");
	Check(Validate(sim).empty(), "6800-correct: parked state is checker-clean (no fabrication)");
	// Recovery: delayed release after proven completion is legitimate.
	Check(sim.EmitRelease(1), "6800-correct: delayed release emitted after completion");
	Check(sim.GuestWaitLabel(label, 0x1181), "6800-correct: guest wait passes after real delayed release");
	Check(sim.RunGuestTask("guest-dependent-after-release", -1, label),
	      "6800-correct: dependent guest work runs after release");
	Check(Validate(sim).empty(), "6800-correct: checker clean after recovery");
}

// (A) 6800/6801 shape, false-pass path: guest wait SUCCEEDS although the
// releasing RELEASE_MEM was never emitted. The fixture's job is to flag it.
void CaseFabricatedCompletion6800Naive() {
	Sim sim(false, 8);
	const uint64_t label = 0x1004278b60ULL; // run-6801 slot shape
	Check(sim.Submit(OpSpec{1, "producer-6801", -1, {}, 0, label, 0xc58, 5, 0, false}) == SubmitOutcome::AcceptedReady,
	      "6801-fabricated: producer accepted (still running)");
	sim.Tick(); // producer started, not complete; its release was lost downstream
	sim.InjectFabricatedLabel(label, 0xc58, /*writer_op=*/1);
	Check(sim.GuestWaitLabel(label, 0xc58), "6801-fabricated: guest fooled into a pass (bug reproduced)");
	const std::vector<Violation> violations = Validate(sim);
	Check(HasViolation(violations, ViolationCode::FabricatedCompletion),
	      "6801-fabricated: checker flags fabricated completion");
	if (HasViolation(violations, ViolationCode::FabricatedCompletion)) {
		g_naive_fabricated_caught += 1;
		NoteCaught("fabricated completion: label wait passed, RELEASE_MEM never emitted (6800/6801)");
	}
}

// (A) naive engine: label at submission + consumer released on producer
// submission. Checker must flag ordering, label timing and guest causality.
void CaseNaiveOrderingViolatesA() {
	Sim sim(/*naive_mode=*/true, 8);
	const uint64_t label = 0x1200;
	Check(sim.Submit(OpSpec{1, "naive-producer", -1, {}, 0, label, 1, 5, 0, false}) == SubmitOutcome::AcceptedReady,
	      "naive-A: producer accepted");
	Check(sim.Submit(OpSpec{2, "naive-consumer", -1, {1}, 0, 0, 1, 0, 0, false}) == SubmitOutcome::AcceptedReady,
	      "naive-A: consumer accepted");
	Check(sim.RunGuestTask("guest-on-submitted-producer", /*requires_op=*/1),
	      "naive-A: guest work runs on mere submission (bug reproduced)");
	Check(sim.GuestWaitLabel(label, 1), "naive-A: label passes at submission time (bug reproduced)");
	sim.Drain();
	const OpState* producer = sim.FindOp(1);
	const OpState* consumer = sim.FindOp(2);
	Check(producer != nullptr && consumer != nullptr && consumer->started_tick < producer->completed_tick,
	      "naive-A: consumer really started before producer completion");
	const std::vector<Violation> violations = Validate(sim);
	Check(HasViolation(violations, ViolationCode::ProducerConsumerOrder), "naive-A: checker flags C1 ordering");
	Check(HasViolation(violations, ViolationCode::LabelBeforeExecution) ||
	          HasViolation(violations, ViolationCode::FabricatedCompletion),
	      "naive-A: checker flags C2 label-before-execution/fabricated pass");
	Check(HasViolation(violations, ViolationCode::GuestCausality), "naive-A: checker flags C4 guest causality");
	if (HasViolation(violations, ViolationCode::ProducerConsumerOrder)) {
		g_naive_ordering_caught += 1;
		NoteCaught("producer/consumer ordering: consumer executed before proven producer completion");
	}
	if (HasViolation(violations, ViolationCode::LabelBeforeExecution) ||
	    HasViolation(violations, ViolationCode::FabricatedCompletion)) {
		g_naive_label_caught += 1;
		NoteCaught("label completion signalled at submission, before execution finished");
	}
}

// (B) correct deferral: unavailable pipeline queues the op; nothing is
// executed/complete/labelled; dependent guest work parks, independent runs;
// after the pipeline is ready the op executes exactly once, then releases.
void CaseCorrectDeferral() {
	Sim sim(false, 8);
	const uint64_t label = 0x1300;
	Check(sim.Submit(OpSpec{1, "deferred-op", /*pipeline=*/7, {}, 0, label, 1, 2, 0, false}) ==
	          SubmitOutcome::AcceptedDeferred,
	      "deferral: unavailable pipeline defers, does not skip (C3)");
	Check(sim.DeferredCount() == 1u, "deferral: op occupies deferred queue");
	sim.Tick();
	sim.Tick();
	const OpState* before = sim.FindOp(1);
	Check(before != nullptr && !before->started && !before->real_completed && !before->fake_completed,
	      "deferral: op not executed while pipeline unavailable");
	Check(sim.LabelValue(label) == 0, "deferral: no fabricated label while deferred");
	Check(!sim.GuestWaitLabel(label, 1), "deferral: guest wait parks");
	Check(!sim.RunGuestTask("guest-dependent", -1, label), "deferral: dependent guest work parks (C4)");
	Check(sim.RunGuestTask("guest-independent"), "deferral: independent guest work proceeds (C4)");
	Check(Validate(sim).empty(), "deferral: checker clean while deferred");
	sim.SetPipelineReady(7);
	sim.Drain();
	const OpState* after = sim.FindOp(1);
	Check(after != nullptr && after->real_completed, "deferral: op executes once pipeline ready");
	Check(sim.StartCount(1) == 1, "deferral: exactly one execution (C3)");
	Check(sim.GuestWaitLabel(label, 1), "deferral: guest wait passes after execution+release");
	Check(sim.RunGuestTask("guest-dependent-after", -1, label), "deferral: dependent guest work runs after proof");
	Check(Validate(sim).empty(), "deferral: checker clean after drain");
}

// (B) naive engine: unavailable pipeline skipped-as-executed. Checker must
// flag skip, fabricated label and guest causality.
void CaseNaiveSkipViolatesB() {
	Sim sim(true, 8);
	const uint64_t label = 0x1400;
	Check(sim.Submit(OpSpec{1, "naive-skipped", /*pipeline=*/9, {}, 0, label, 1, 1, 0, false}) ==
	          SubmitOutcome::NaiveFakeCompleted,
	      "naive-B: unavailable pipeline skipped (bug reproduced)");
	const OpState* op = sim.FindOp(1);
	Check(op != nullptr && op->fake_completed && !op->real_completed && sim.StartCount(1) == 0,
	      "naive-B: completion claimed with zero executions");
	Check(sim.GuestWaitLabel(label, 1), "naive-B: fabricated label passes guest wait (bug reproduced)");
	Check(sim.RunGuestTask("guest-on-skip", /*requires_op=*/1), "naive-B: dependent guest work runs on skip");
	const std::vector<Violation> violations = Validate(sim);
	Check(HasViolation(violations, ViolationCode::SkippedAsExecuted), "naive-B: checker flags C3 skipped-as-executed");
	Check(HasViolation(violations, ViolationCode::FabricatedCompletion), "naive-B: checker flags fabricated label");
	Check(HasViolation(violations, ViolationCode::GuestCausality), "naive-B: checker flags C4 guest causality");
	if (HasViolation(violations, ViolationCode::SkippedAsExecuted)) {
		g_naive_skip_caught += 1;
		NoteCaught("unavailable pipeline skipped-as-executed and reported complete to guest");
	}
}

// (B) compile-storm burst, correct engine: 200 unavailable-pipeline ops in
// one tick against capacity 32 (scaled-down analog of the 6802 skip storm).
// Overflow is explicit, retryable backpressure; drain+retry runs all once.
void CaseCompileStormCorrect() {
	Sim sim(false, /*capacity=*/32);
	constexpr int kBurst = 200;
	std::vector<int> rejected;
	int accepted_deferred = 0;
	for (int i = 0; i < kBurst; ++i) {
		const OpSpec spec{i, "storm-op", 1000 + i, {}, 0, 0x2000ULL + static_cast<uint64_t>(i), 1, 1, 0, false};
		const SubmitOutcome outcome = sim.Submit(spec);
		if (outcome == SubmitOutcome::AcceptedDeferred) {
			accepted_deferred += 1;
		} else {
			Check(outcome == SubmitOutcome::RejectedBackpressure, "storm: overflow is explicit backpressure (C5)");
			rejected.push_back(i);
		}
	}
	Check(accepted_deferred == 32, "storm: exactly capacity-many ops deferred");
	Check(static_cast<int>(rejected.size()) == kBurst - 32, "storm: remainder rejected for caller retry");
	Check(sim.deferred_high_water <= 32u, "storm: deferred high-water within bound (C5)");
	Check(sim.executions.empty(), "storm: nothing executed while pipelines unavailable");
	Check(sim.LabelValue(0x2000) == 0 && sim.LabelValue(0x2000ULL + 199) == 0, "storm: no fabricated labels");
	Check(Validate(sim).empty(), "storm: checker clean mid-burst (deferral is not a violation)");
	// Pipelines arrive; queued ops drain exactly once.
	for (int i = 0; i < kBurst; ++i) sim.SetPipelineReady(1000 + i);
	sim.Drain();
	Check(sim.executions.size() == 32u, "storm: deferred set drained after pipelines ready");
	// Caller retries the backpressured submissions; their pipelines are ready now.
	for (int id : rejected) {
		Check(sim.Submit(OpSpec{id, "storm-op", 1000 + id, {}, 0, 0x2000ULL + static_cast<uint64_t>(id), 1, 1, 0, false}) ==
		          SubmitOutcome::AcceptedReady,
		      "storm: retry accepted after drain");
	}
	sim.Drain();
	bool all_once = true;
	for (int i = 0; i < kBurst; ++i) {
		const OpState* op = sim.FindOp(i);
		if (op == nullptr || !op->real_completed || sim.StartCount(i) != 1) all_once = false;
		if (sim.LabelValue(0x2000ULL + static_cast<uint64_t>(i)) != 1) all_once = false;
	}
	Check(all_once, "storm: every burst op eventually executed exactly once and labelled");
	Check(sim.deferred_high_water <= 32u, "storm: bound held for the whole burst (C5)");
	Check(Validate(sim).empty(), "storm: checker clean after drain+retry");
}

// (B) compile-storm burst, naive engine: every unavailable op is fabricated
// complete in the same tick. Checker must count them all.
void CaseCompileStormNaive() {
	Sim sim(true, 32);
	constexpr int kBurst = 40;
	for (int i = 0; i < kBurst; ++i) {
		Check(sim.Submit(OpSpec{i, "naive-storm-op", 3000 + i, {}, 0, 0x3000ULL + static_cast<uint64_t>(i), 1, 1, 0,
		                        false}) == SubmitOutcome::NaiveFakeCompleted,
		      "naive-storm: unavailable op fabricated complete (bug reproduced)");
	}
	Check(sim.executions.empty(), "naive-storm: zero real executions behind 40 completions");
	const std::vector<Violation> violations = Validate(sim);
	Check(CountViolation(violations, ViolationCode::SkippedAsExecuted) == kBurst,
	      "naive-storm: checker flags every skipped-as-executed op");
	if (CountViolation(violations, ViolationCode::SkippedAsExecuted) == kBurst) {
		g_naive_skip_caught += 1;
		NoteCaught("compile-storm burst: 40 unavailable pipelines all skipped-as-executed in one tick");
	}
}

// (B) backpressure retry semantics, small deterministic form: a rejected op
// is retained by the caller (not silently dropped), executes only after a
// post-drain retry, and never before the ops queued ahead of it (C3+C5).
void CaseBackpressureRetry() {
	Sim sim(false, /*capacity=*/2);
	Check(sim.Submit(OpSpec{1, "bp-a", 50, {}, 0, 0, 1, 1, 0, false}) == SubmitOutcome::AcceptedDeferred,
	      "backpressure: first op deferred");
	Check(sim.Submit(OpSpec{2, "bp-b", 51, {}, 0, 0, 1, 1, 0, false}) == SubmitOutcome::AcceptedDeferred,
	      "backpressure: second op deferred");
	Check(sim.Submit(OpSpec{3, "bp-c", 52, {}, 0, 0, 1, 1, 0, false}) == SubmitOutcome::RejectedBackpressure,
	      "backpressure: third op explicitly rejected, not dropped-as-executed");
	Check(sim.FindOp(3) == nullptr, "backpressure: rejected op has no execution state");
	sim.SetPipelineReady(50);
	sim.SetPipelineReady(51);
	sim.Drain();
	Check(sim.FindOp(1)->real_completed && sim.FindOp(2)->real_completed, "backpressure: queued ops drained");
	Check(sim.StartCount(3) == 0, "backpressure: rejected op never ran before retry");
	Check(!sim.PipelineReady(52) && sim.FindOp(3) == nullptr,
	      "backpressure: retry still gated on its pipeline (no state created)");
	sim.SetPipelineReady(52);
	Check(sim.Submit(OpSpec{3, "bp-c", 52, {}, 0, 0, 1, 1, 0, false}) == SubmitOutcome::AcceptedReady,
	      "backpressure: retry accepted once pipeline ready and queue drained");
	sim.Drain();
	const OpState* c = sim.FindOp(3);
	Check(c != nullptr && c->real_completed && sim.StartCount(3) == 1, "backpressure: retried op executes exactly once");
	Check(Validate(sim).empty(), "backpressure: checker clean");
}

// (A/C6) LABEL-PARK mirror: a queue front gated on a label whose RELEASE_MEM
// was dropped parks its whole queue; the other queue proceeds. After the
// delayed release, front then follower run in order. Naive ignores the gate.
void CaseLabelParkFrontOnly() {
	Sim sim(false, 8);
	const uint64_t gate = 0x1500;
	Check(sim.Submit(OpSpec{1, "park-producer", -1, {}, 1, gate, 1, 1, 0, /*drop_release=*/true}) ==
	          SubmitOutcome::AcceptedReady,
	      "park: producer accepted (release will be dropped)");
	Check(sim.Submit(OpSpec{2, "park-front", -1, {}, 0, 0, 1, 1, gate, false}) == SubmitOutcome::AcceptedReady,
	      "park: gated queue front accepted");
	Check(sim.Submit(OpSpec{3, "park-behind", -1, {}, 0, 0, 1, 1, 0, false}) == SubmitOutcome::AcceptedReady,
	      "park: follower accepted behind front");
	Check(sim.Submit(OpSpec{4, "free-other-queue", -1, {}, 1, 0, 1, 1, 0, false}) == SubmitOutcome::AcceptedReady,
	      "park: other-queue op accepted");
	sim.Drain();
	Check(sim.FindOp(1)->real_completed, "park: producer executed (release dropped)");
	Check(sim.FindOp(4)->real_completed, "park: other queue proceeds while front parked (C6)");
	Check(!sim.FindOp(2)->started, "park: gated front does not start");
	Check(!sim.FindOp(3)->started, "park: follower does not overtake parked front (C6)");
	Check(Validate(sim).empty(), "park: checker clean while parked");
	Check(sim.EmitRelease(1), "park: delayed release emitted");
	sim.Drain();
	Check(sim.FindOp(2)->started && sim.FindOp(3)->started, "park: front and follower run after release");
	if (sim.FindOp(2)->started && sim.FindOp(3)->started) {
		Check(sim.FindOp(3)->started_tick >= sim.FindOp(2)->completed_tick, "park: per-queue order preserved");
	}
	Check(Validate(sim).empty(), "park: checker clean after unpark");

	// Naive counterpart: gate ignored, front starts under an unpassed gate.
	Sim naive(true, 8);
	Check(naive.Submit(OpSpec{1, "naive-park-producer", -1, {}, 1, gate, 1, 5, 0, false}) == SubmitOutcome::AcceptedReady,
	      "park-naive: producer accepted");
	Check(naive.Submit(OpSpec{2, "naive-park-front", -1, {}, 0, 0, 1, 1, gate, false}) == SubmitOutcome::AcceptedReady,
	      "park-naive: gated front accepted");
	naive.Drain();
	Check(naive.FindOp(2)->started, "park-naive: front started behind unsatisfied gate (bug reproduced)");
	const std::vector<Violation> violations = Validate(naive);
	Check(HasViolation(violations, ViolationCode::GateBypass), "park-naive: checker flags C6 gate bypass");
	if (HasViolation(violations, ViolationCode::GateBypass)) {
		g_naive_ordering_caught += 1;
		NoteCaught("queue-front gate bypass: op started while its queue front was parked");
	}
}

} // namespace

int main() {
	std::printf("[fixture-order] producer/consumer + unavailable-pipeline deferral fixture\n");
	CaseCorrectChain();
	CaseLabelTiming();
	CaseDroppedRelease6800Correct();
	CaseFabricatedCompletion6800Naive();
	CaseNaiveOrderingViolatesA();
	CaseCorrectDeferral();
	CaseNaiveSkipViolatesB();
	CaseCompileStormCorrect();
	CaseCompileStormNaive();
	CaseBackpressureRetry();
	CaseLabelParkFrontOnly();

	// The fixture proves itself only if every naive violation class was
	// actually demonstrated against the checker in this run.
	Check(g_naive_ordering_caught >= 1, "meta: naive producer/consumer ordering violation demonstrated");
	Check(g_naive_label_caught >= 1, "meta: naive label-before-execution violation demonstrated");
	Check(g_naive_fabricated_caught >= 1, "meta: fabricated-completion (6800/6801) violation demonstrated");
	Check(g_naive_skip_caught >= 1, "meta: naive skipped-as-executed violation demonstrated");

	std::printf("native_backend_producer_consumer_fixture: %s (%d checks, %d failures, naive caught: ordering=%d label=%d skip=%d fabricated=%d)\n",
	            g_failures == 0 ? "ok" : "FAILED", g_checks, g_failures, g_naive_ordering_caught, g_naive_label_caught,
	            g_naive_skip_caught, g_naive_fabricated_caught);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_PRODUCER_CONSUMER_FIXTURE_TEST_MAIN
