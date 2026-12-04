#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_COMPILESCHEDULING_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_COMPILESCHEDULING_H_

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <optional>
#include <ranges>
#include <stop_token>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace Libs::Graphics {

// Compile workers are bounded twice: hardware concurrency decides how many
// translations can overlap, and the host's *available* memory decides how many
// of those are safe to keep resident. The old fixed formula (half the CPUs,
// never below six) remains the plentiful-memory default so existing machines
// warm the same way; under pressure the count shrinks instead of trading the
// whole emulator for compile throughput.
inline constexpr uint32_t MinCompileWorkers       = 1;
inline constexpr uint32_t DefaultCompileWorkers   = 6;
inline constexpr uint32_t MaxCompileWorkers       = 16;
inline constexpr uint64_t CompileWorkerFootprint  = 512ull << 20u;
inline constexpr uint32_t MinCompileQueueLimit    = 32;
inline constexpr uint32_t MaxCompileQueueLimit    = 4096;
inline constexpr uint32_t DefaultQueuePerWorker   = 32;
inline constexpr uint32_t MinAsyncQueueLimit      = 64;
inline constexpr uint32_t MaxAsyncQueueLimit      = 4096;
inline constexpr uint32_t DefaultAsyncQueuePerWorker = 64;

struct CompileWorkerPlan {
	uint32_t workers         = DefaultCompileWorkers;
	uint32_t cpu_workers     = DefaultCompileWorkers;
	uint32_t memory_workers  = MaxCompileWorkers;
	uint64_t usable_memory   = 0;
	bool     env_override    = false;
	bool     memory_limited  = false;
	bool     cpu_limited     = false;
	bool     hard_capped     = false;
};

[[nodiscard]] inline uint32_t ParsePositiveU32(const char* text, uint32_t fallback) {
	if (text == nullptr || *text == '\0') return fallback;
	uint64_t   value = 0;
	const char* at   = text;
	for (; *at != '\0'; ++at) {
		if (*at < '0' || *at > '9') return fallback;
		if (value > (std::numeric_limits<uint64_t>::max() - 9u) / 10u) return fallback;
		value = value * 10u + static_cast<uint64_t>(*at - '0');
	}
	if (value == 0) return fallback;
	return static_cast<uint32_t>(std::min<uint64_t>(value, std::numeric_limits<uint32_t>::max()));
}

[[nodiscard]] inline uint32_t DefaultCompileWorkerTarget(uint32_t cpus) {
	return std::clamp<uint32_t>(std::max(1u, cpus) / 2u, DefaultCompileWorkers, MaxCompileWorkers);
}

// `available` and `reserve` are host memory bytes. A missing sample keeps the
// CPU-derived count; a sample below the reserve leaves one worker so a compile
// can still make progress without letting a pool amplify memory pressure.
[[nodiscard]] inline CompileWorkerPlan PlanCompileWorkers(uint32_t cpus,
                                                          std::optional<uint64_t> available,
                                                          uint64_t reserve, const char* requested) {
	CompileWorkerPlan plan;
	plan.cpu_workers = DefaultCompileWorkerTarget(cpus);
	plan.workers     = plan.cpu_workers;

	const auto parsed = ParsePositiveU32(requested, 0);
	if (parsed != 0) {
		plan.env_override = true;
		plan.workers      = std::clamp(parsed, MinCompileWorkers, MaxCompileWorkers);
		plan.hard_capped  = parsed > MaxCompileWorkers;
	}

	if (available) {
		plan.usable_memory = *available > reserve ? *available - reserve : 0;
		const auto memory_workers = static_cast<uint32_t>(
		    std::clamp<uint64_t>(plan.usable_memory / CompileWorkerFootprint, MinCompileWorkers, MaxCompileWorkers));
		plan.memory_workers = memory_workers;
		if (memory_workers < plan.workers) {
			plan.workers        = memory_workers;
			plan.memory_limited = true;
		}
	}
	plan.cpu_limited = plan.workers < plan.cpu_workers;
	return plan;
}

[[nodiscard]] inline uint32_t CompileQueueLimit(uint32_t workers, const char* requested) {
	const auto parsed = ParsePositiveU32(requested, 0);
	if (parsed != 0) return std::clamp(parsed, MinCompileQueueLimit, MaxCompileQueueLimit);
	const auto scaled = static_cast<uint32_t>(std::max(workers, 1u)) * DefaultQueuePerWorker;
	return std::clamp(scaled, MinCompileQueueLimit, MaxCompileQueueLimit);
}

[[nodiscard]] inline uint32_t AsyncQueueLimit(uint32_t workers, const char* requested) {
	const auto parsed = ParsePositiveU32(requested, 0);
	if (parsed != 0) return std::clamp(parsed, MinAsyncQueueLimit, MaxAsyncQueueLimit);
	const auto scaled = static_cast<uint32_t>(std::max(workers, 1u)) * DefaultAsyncQueuePerWorker;
	return std::clamp(scaled, MinAsyncQueueLimit, MaxAsyncQueueLimit);
}

// Tracks the keys of queued/running shader compiles. The owner serializes all
// calls together with its program lock, so no internal lock is needed.
//
// A key is queued once even if several draws ask for it. A queued key can be
// cancelled before a worker starts it (WaitForCompile uses this to take over a
// speculative compile); a running key is only marked cancelled because the
// recompiler itself cannot be interrupted safely. Completing a running key
// records the observed compile duration for the metrics line.
template <class Key, class Hash = std::hash<Key>>
class CompileTracker {
public:
	enum class Admission { Queued, Duplicate, Full };

	struct Metrics {
		uint64_t queued       = 0;
		uint64_t running      = 0;
		uint64_t peak_queued  = 0;
		uint64_t queued_total = 0;
		uint64_t deduped      = 0;
		uint64_t rejected_full = 0;
		uint64_t cancelled    = 0;
		uint64_t completed    = 0;
		uint64_t failed       = 0;
		uint64_t total_ns     = 0;
		uint64_t max_ns       = 0;
	};

	explicit CompileTracker(uint32_t queue_limit = 256) : m_queue_limit(std::max(queue_limit, MinCompileQueueLimit)) {}

	void SetQueueLimit(uint32_t limit) { m_queue_limit = std::max(limit, MinCompileQueueLimit); }
	[[nodiscard]] uint32_t QueueLimit() const { return m_queue_limit; }
	[[nodiscard]] bool Contains(const Key& key) const { return m_entries.contains(key); }
	[[nodiscard]] bool Running(const Key& key) const {
		const auto found = m_entries.find(key);
		return found != m_entries.end() && found->second.running;
	}
	[[nodiscard]] std::size_t Size() const { return m_entries.size(); }
	[[nodiscard]] Metrics Snapshot() const { return m_metrics; }

	Admission Queue(const Key& key, std::optional<std::stop_source> cancel = std::nullopt) {
		if (m_entries.contains(key)) {
			++m_metrics.deduped;
			return Admission::Duplicate;
		}
		if (m_metrics.queued >= m_queue_limit) {
			++m_metrics.rejected_full;
			return Admission::Full;
		}
		Entry entry;
		entry.cancel = std::move(cancel);
		m_entries.emplace(key, std::move(entry));
		++m_metrics.queued;
		++m_metrics.queued_total;
		m_metrics.peak_queued = std::max(m_metrics.peak_queued, m_metrics.queued);
		return Admission::Queued;
	}

	// Inserts a key that is compiled by the calling thread immediately; the
	// queue limit does not apply because there is no queued job to bound.
	bool QueueDirect(const Key& key, std::optional<std::stop_source> cancel = std::nullopt) {
		if (m_entries.contains(key)) {
			++m_metrics.deduped;
			return false;
		}
		Entry entry;
		entry.cancel = std::move(cancel);
		m_entries.emplace(key, std::move(entry));
		++m_metrics.queued;
		++m_metrics.queued_total;
		m_metrics.peak_queued = std::max(m_metrics.peak_queued, m_metrics.queued);
		return true;
	}

	// Returns false when the key was cancelled (or already finished) while it
	// waited in the queue, so the worker can skip the compile without asking
	// the admission controller for a slot.
	bool MarkRunning(const Key& key) {
		auto found = m_entries.find(key);
		if (found == m_entries.end()) return false;
		if (found->second.cancel && found->second.cancel->stop_requested()) return false;
		if (!found->second.running) {
			found->second.running = true;
			found->second.started = Clock::now();
			if (m_metrics.queued != 0) --m_metrics.queued;
			++m_metrics.running;
		}
		return true;
	}

	// Cancels only work that has not started. Returns true when the caller can
	// now compile the key itself without duplicating a running background job.
	bool CancelQueued(const Key& key) {
		auto found = m_entries.find(key);
		if (found == m_entries.end() || found->second.running) return false;
		if (found->second.cancel) found->second.cancel->request_stop();
		m_entries.erase(found);
		if (m_metrics.queued != 0) --m_metrics.queued;
		++m_metrics.cancelled;
		return true;
	}

	// Best-effort cancellation for work that already started. The compile is
	// allowed to finish; its result is dropped by the scheduler owner.
	bool CancelRunning(const Key& key) {
		auto found = m_entries.find(key);
		if (found == m_entries.end() || !found->second.running) return false;
		if (found->second.cancel) found->second.cancel->request_stop();
		if (!found->second.cancelled) {
			found->second.cancelled = true;
			++m_metrics.cancelled;
		}
		return true;
	}

	bool Cancel(const Key& key) { return CancelQueued(key) || CancelRunning(key); }

	void Complete(const Key& key, bool success) {
		auto found = m_entries.find(key);
		if (found == m_entries.end()) return;
		if (found->second.running) {
			const auto elapsed = std::chrono::steady_clock::now() - found->second.started;
			const auto ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
			m_metrics.total_ns += ns;
			m_metrics.max_ns = std::max(m_metrics.max_ns, ns);
			if (m_metrics.running != 0) --m_metrics.running;
		} else if (m_metrics.queued != 0) {
			--m_metrics.queued;
		}
		m_entries.erase(found);
		(success ? m_metrics.completed : m_metrics.failed)++;
	}

	// Shutdown/abandonment path: forget every key and request cancellation for
	// the ones that still carry a stop source.
	void CancelAll() {
		for (auto& entry: m_entries | std::views::values) {
			if (entry.cancel) entry.cancel->request_stop();
			++m_metrics.cancelled;
		}
		if (m_metrics.running != 0) m_metrics.running = 0;
		m_metrics.queued = 0;
		m_entries.clear();
	}

private:
	struct Entry {
		bool                          running   = false;
		bool                          cancelled = false;
		std::optional<std::stop_source> cancel;
		std::chrono::steady_clock::time_point started {};
	};
	using Clock = std::chrono::steady_clock;

	uint32_t                              m_queue_limit;
	Metrics                               m_metrics;
	std::unordered_map<Key, Entry, Hash>  m_entries;
};

}

#endif
