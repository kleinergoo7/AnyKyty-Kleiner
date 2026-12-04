#include "graphics/host_gpu/renderer/pipeline/compileScheduling.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <stop_token>
#include <thread>

namespace {

using namespace Libs::Graphics;

int g_failures = 0;

void Check(bool condition, const char* what) {
	if (condition) return;
	std::fprintf(stderr, "FAILED: %s\n", what);
	g_failures++;
}

void WorkerBounds() {
	constexpr uint64_t GiB = 1ull << 30u;

	auto plan = PlanCompileWorkers(32, std::nullopt, 0, nullptr);
	Check(plan.workers == 16, "32 CPUs keep the hard 16 worker cap");
	Check(plan.cpu_workers == 16 && !plan.memory_limited, "a missing memory sample keeps the CPU target");

	plan = PlanCompileWorkers(8, std::nullopt, 0, nullptr);
	Check(plan.workers == 6, "8 CPUs keep the historical six-worker default");

	plan = PlanCompileWorkers(4, std::nullopt, 0, nullptr);
	Check(plan.workers == 6, "a small CPU keeps the conservative six-worker default");

	plan = PlanCompileWorkers(32, 8 * GiB, 4 * GiB, nullptr);
	Check(plan.workers == 8, "available memory above the reserve bounds the pool to 512 MiB per worker");
	Check(plan.memory_limited && plan.cpu_limited, "the memory bound is reported");

	plan = PlanCompileWorkers(32, 3 * GiB, 4 * GiB, nullptr);
	Check(plan.workers == 1, "a sample below the reserve leaves one worker");
	Check(plan.usable_memory == 0 && plan.memory_limited, "the usable-memory floor is explicit");

	plan = PlanCompileWorkers(32, 64 * GiB, 12 * GiB, "3");
	Check(plan.workers == 3 && plan.env_override, "KYTY_COMPILE_WORKERS overrides the CPU target");

	plan = PlanCompileWorkers(32, 64 * GiB, 12 * GiB, "64");
	Check(plan.workers == MaxCompileWorkers && plan.hard_capped, "a huge override is capped at 16");

	plan = PlanCompileWorkers(32, 64 * GiB, 12 * GiB, "nonsense");
	Check(plan.workers == 16 && !plan.env_override, "an invalid override keeps the CPU target");

	plan = PlanCompileWorkers(32, 2 * GiB, 4 * GiB, "8");
	Check(plan.workers == 1, "the explicit worker request still yields to memory safety");

	Check(CompileQueueLimit(6, nullptr) == 192, "the queue scales with the worker count");
	Check(CompileQueueLimit(6, "7") == MinCompileQueueLimit, "a tiny queue override is clamped up");
	Check(CompileQueueLimit(6, "99999") == MaxCompileQueueLimit, "a huge queue override is clamped down");
	Check(AsyncQueueLimit(4, nullptr) == 256, "the async queue scales with its workers");
	Check(AsyncQueueLimit(4, "32") == MinAsyncQueueLimit, "a tiny async queue override is clamped up");
}

void DedupAndBound() {
	CompileTracker<uint64_t> tracker(MinCompileQueueLimit);
	Check(tracker.QueueLimit() == MinCompileQueueLimit, "the tracker enforces the public queue floor");
	Check(tracker.Queue(1) == CompileTracker<uint64_t>::Admission::Queued, "the first key is queued");
	Check(tracker.Queue(1) == CompileTracker<uint64_t>::Admission::Duplicate, "a second request for the same key is deduped");
	for (uint64_t key = 2; key <= MinCompileQueueLimit; key++) {
		Check(tracker.Queue(key) == CompileTracker<uint64_t>::Admission::Queued, "keys fill the queue");
	}
	Check(tracker.Queue(MinCompileQueueLimit + 1) == CompileTracker<uint64_t>::Admission::Full,
	      "the next key is refused when the queue is full");
	auto metrics = tracker.Snapshot();
	Check(metrics.queued == MinCompileQueueLimit, "only the bounded number of keys are queued");
	Check(metrics.deduped == 1, "the duplicate is counted");
	Check(metrics.rejected_full == 1, "the full refusal is counted");
	Check(metrics.peak_queued == MinCompileQueueLimit, "the queue peak is recorded");

	Check(tracker.MarkRunning(1), "a queued key can start");
	Check(metrics.queued == MinCompileQueueLimit, "the previous snapshot is immutable");
	metrics = tracker.Snapshot();
	Check(metrics.queued == MinCompileQueueLimit - 1 && metrics.running == 1,
	      "starting moves one key from queued to running");
	std::this_thread::sleep_for(std::chrono::milliseconds(1));
	tracker.Complete(1, true);
	metrics = tracker.Snapshot();
	Check(metrics.running == 0 && metrics.completed == 1, "completion clears the running slot");
	Check(metrics.total_ns >= 1'000'000 && metrics.max_ns >= 1'000'000, "a compile duration is measured");
	Check(!tracker.Contains(1), "a completed key is no longer in flight");
}

void Cancellation() {
	CompileTracker<uint64_t> tracker(4);
	std::stop_source         queued_stop;
	Check(tracker.Queue(10, queued_stop) == CompileTracker<uint64_t>::Admission::Queued, "a cancellable key is queued");
	Check(tracker.CancelQueued(10), "a queued key can be cancelled before it starts");
	Check(queued_stop.stop_requested(), "cancelling a queued key requests the worker stop token");
	Check(!tracker.Contains(10), "a cancelled queued key is forgotten");
	auto metrics = tracker.Snapshot();
	Check(metrics.queued == 0 && metrics.cancelled == 1, "queued cancellation is counted");
	Check(!tracker.CancelQueued(10), "cancelling an absent key is a no-op");
	Check(!tracker.MarkRunning(10), "a cancelled key cannot be started later");

	std::stop_source running_stop;
	Check(tracker.Queue(11, running_stop) == CompileTracker<uint64_t>::Admission::Queued, "a running key starts queued");
	Check(tracker.MarkRunning(11), "the key enters the running state");
	Check(!tracker.CancelQueued(11), "CancelQueued refuses a running job");
	Check(tracker.CancelRunning(11), "CancelRunning marks the running job cancelled");
	Check(running_stop.stop_requested(), "running cancellation requests the stop token");
	Check(tracker.Contains(11), "a running job stays tracked until it finishes");
	metrics = tracker.Snapshot();
	Check(metrics.running == 1 && metrics.cancelled == 2, "both cancellations are counted");
	tracker.Complete(11, false);
	metrics = tracker.Snapshot();
	Check(metrics.running == 0 && metrics.failed == 1, "an abandoned running job completes as failed");

	CompileTracker<uint64_t> direct(1);
	Check(direct.QueueDirect(20), "a direct compile is tracked even when the queue is full");
	Check(!direct.QueueDirect(20), "a direct compile also dedups");
	Check(direct.QueueDirect(21), "the queue limit does not apply to direct compiles");
	direct.CancelAll();
	Check(direct.Size() == 0, "shutdown forgets all in-flight keys");
}

}

int main() {
	WorkerBounds();
	DedupAndBound();
	Cancellation();
	if (g_failures != 0) {
		std::fprintf(stderr, "kyty_shim_async_compile_scheduling: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("kyty_shim_async_compile_scheduling: ok\n");
	return 0;
}
