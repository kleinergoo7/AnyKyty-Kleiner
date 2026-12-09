#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "graphics/host_gpu/renderer/pipeline/pipelineSeed.h"

namespace Libs::Graphics {

inline std::vector<std::filesystem::path> FindManifestFiles(std::span<const std::filesystem::path> folders,
                                                            const std::string& title, const std::string& stem) {
	std::vector<std::filesystem::path> files;
	if (folders.empty()) return files;

	const auto append = [&](const std::filesystem::path& path) {
		std::error_code error;
		if (std::filesystem::is_regular_file(path, error) && std::ranges::find(files, path) == files.end()) {
			files.push_back(path);
		}
	};
	for (const auto& folder: folders) {
		append(folder / (stem + ".kpm"));
	}
	if (files.empty()) {
		const auto prefix = std::filesystem::path(title + "_");
		for (const auto& folder: folders) {
			std::error_code error;
			for (const auto& entry: std::filesystem::directory_iterator(folder, error)) {
				const auto path = entry.path();
				if (path.filename().native().starts_with(prefix.native()) && path.extension() == ".kpm") {
					append(path);
				}
			}
		}
	}
	append(folders.back() / (stem + ".shared.kpm"));
	for (const auto& folder: folders) {
		append(folder / (stem + ".compute.kpm"));
		append(folder / (stem + ".graphics.kpm"));
	}
	return files;
}

// A fresh run (a reset cache or a new profile) can still start from a manifest
// written by an earlier session. The seed is read like any other manifest; it
// is not the recording destination, and normal cache entries are appended
// first so they win on duplicate identities. Only the current title/version
// names are accepted; recipes from another APP_VER are not mixed in.
// Returns the number of seed entries appended.
inline std::size_t AppendManifestSeed(std::vector<std::filesystem::path>& files, const std::filesystem::path& seed,
                                      const std::string& title, const std::string& stem) {
	const auto append = [&](const std::filesystem::path& path) {
		std::error_code error;
		if (ManifestSeedNameAllowed(path, title, stem) && std::filesystem::is_regular_file(path, error) &&
		    std::ranges::find(files, path) == files.end()) {
			files.push_back(path);
			return size_t {1};
		}
		return size_t {0};
	};
	if (seed.empty()) return 0;
	std::error_code error;
	if (std::filesystem::is_regular_file(seed, error)) return append(seed);
	if (!std::filesystem::is_directory(seed, error)) return 0;
	return append(seed / (stem + ".kpm")) + append(seed / (title + ".kpm")) +
	       append(seed / (stem + ".shared.kpm")) + append(seed / (stem + ".compute.kpm")) +
	       append(seed / (stem + ".graphics.kpm"));
}

inline auto NextManifestModule(std::deque<uint32_t>& jobs, std::span<const uint32_t> ranks,
                               std::span<const std::size_t> guest_words, bool allow_large, bool prefer_large) {
	constexpr std::size_t SmallGuestWords = 2048;
	const auto small = [&](uint32_t job) { return guest_words[job] <= SmallGuestWords; };
	if (!allow_large) return std::ranges::find_if(jobs, small);
	if (prefer_large && !jobs.empty()) {
		const auto rank = [&](uint32_t job) { return ranks[job]; };
		const auto last = std::prev(std::ranges::upper_bound(jobs, rank(jobs.front()), {}, rank));
		if (!small(*last)) return last;
	}
	return jobs.begin();
}

// A draw or dispatch that waits for a compute pipeline must not sit behind
// unrelated large jobs that were queued earlier. The queue keeps FIFO order for
// everything else; this returns the first job the caller marks as wanted.
template <class Jobs, class Wanted>
[[nodiscard]] std::optional<std::size_t> NextWantedJob(const Jobs& jobs, Wanted&& wanted) {
	for (std::size_t i = 0; i < jobs.size(); ++i) {
		if (wanted(jobs[i])) return i;
	}
	return std::nullopt;
}

// A foreground dispatch waits for a compute job another worker owns. A job
// that is still queued or running with a live worker is worth waiting for; a
// job that vanished, errored out, or has no worker left that can take it must
// not wedge the render thread, so the foreground compiles it itself.
struct ComputeDemandLiveness {
	bool stopping = false;
	// The manifest still holds the job (large-compute FIFO, deferred compile,
	// or promotion) or an async/rehydrate worker is running it.
	bool manifest_queued = false;
	bool manifest_running = false;
	bool manifest_serviceable = false;
	bool async_queued = false;
	bool async_running = false;
	bool async_serviceable = false;
};

enum class ComputeDemandAction : uint8_t { Wait, CompileFallback };

[[nodiscard]] constexpr ComputeDemandAction ComputeDemandNext(const ComputeDemandLiveness& liveness) {
	if (liveness.stopping) return ComputeDemandAction::CompileFallback;
	if (liveness.manifest_queued || liveness.manifest_running) {
		return liveness.manifest_serviceable ? ComputeDemandAction::Wait : ComputeDemandAction::CompileFallback;
	}
	if (liveness.async_queued || liveness.async_running) {
		return liveness.async_serviceable ? ComputeDemandAction::Wait : ComputeDemandAction::CompileFallback;
	}
	// Nothing owns the pending entry any more: a worker failed, was cancelled,
	// or the queue entry was dropped. Compiling here is the recovery.
	return ComputeDemandAction::CompileFallback;
}

[[nodiscard]] constexpr const char* ComputeDemandFallbackReason(const ComputeDemandLiveness& liveness) {
	if (liveness.stopping) return "async-stopping";
	if (liveness.manifest_running || liveness.manifest_queued) return "manifest-worker-unavailable";
	if (liveness.async_running || liveness.async_queued) return "async-worker-unavailable";
	return "job-vanished";
}

inline constexpr uint8_t ManifestPipelineFailed  = UINT8_MAX;
inline constexpr uint8_t ManifestPipelineSkipped = UINT8_MAX - 1;

enum class ManifestStage { Pending, Built, Failed, Refused };

struct ManifestPipelineChange {
	bool queue   = false;
	int  skipped = 0;
};

inline constexpr uint32_t ManifestNoStage = UINT32_MAX;

inline std::vector<std::array<uint32_t, 4>> GenericStageProjections(const std::array<uint32_t, 4>& stages,
                                                                    std::span<const uint32_t>      exact,
                                                                    std::span<const uint32_t>      generic) {
	std::vector<std::array<uint32_t, 4>> projections;
	std::array<uint32_t, 4>              own = stages;
	uint32_t                             present = 0;
	uint32_t                             capable = 0;
	for (std::size_t slot = 0; slot < stages.size(); ++slot) {
		if (stages[slot] == ManifestNoStage) continue;
		if (stages[slot] >= exact.size()) return projections;
		own[slot] = exact[stages[slot]];
		present |= 1u << slot;
		if (stages[slot] < generic.size() && generic[stages[slot]] != ManifestNoStage) capable |= 1u << slot;
	}
	const bool pair = std::popcount(present) <= 2;
	if (capable == 0u || (!pair && capable != present)) return projections;
	for (uint32_t subset = capable; subset != 0u; subset = (subset - 1u) & capable) {
		if (!pair && subset != present) continue;
		auto candidate = own;
		for (std::size_t slot = 0; slot < stages.size(); ++slot) {
			if ((subset & (1u << slot)) != 0u) candidate[slot] = generic[stages[slot]];
		}
		if (candidate != own && std::ranges::find(projections, candidate) == projections.end()) {
			projections.push_back(candidate);
		}
	}
	return projections;
}

template <typename Accepted>
[[nodiscard]] std::array<uint32_t, 4> GenericStageUpgrade(const std::array<uint32_t, 4>& stages,
                                                          std::span<const uint32_t> generic_of, Accepted&& accepted) {
	auto upgraded = stages;
	for (auto& stage: upgraded) {
		if (stage == ManifestNoStage || stage >= generic_of.size()) continue;
		const auto generic = generic_of[stage];
		if (generic != ManifestNoStage && accepted(generic)) stage = generic;
	}
	return upgraded;
}

template <typename Accepted, typename Prepared>
[[nodiscard]] bool ExactStagesSuperseded(const std::array<uint32_t, 4>& stages, std::span<const uint32_t> generic_of,
                                         Accepted&& accepted, Prepared&& prepared) {
	const auto upgraded = GenericStageUpgrade(stages, generic_of, accepted);
	return upgraded != stages && prepared(upgraded);
}

inline void AddManifestStage(uint8_t& missing, ManifestStage stage) {
	if (stage == ManifestStage::Failed) {
		missing = ManifestPipelineFailed;
	} else if (stage == ManifestStage::Refused) {
		if (missing != ManifestPipelineFailed) missing = ManifestPipelineSkipped;
	} else if (stage == ManifestStage::Pending && missing != ManifestPipelineFailed &&
	           missing != ManifestPipelineSkipped) {
		++missing;
	}
}

inline ManifestPipelineChange FinishManifestPipelineStages(uint8_t missing) {
	if (missing == ManifestPipelineSkipped) return {.skipped = 1};
	return {.queue = missing == 0};
}

inline ManifestPipelineChange SettleManifestStage(uint8_t& missing, ManifestStage stage) {
	switch (stage) {
		case ManifestStage::Pending: return {};
		case ManifestStage::Built:
			if (missing == ManifestPipelineFailed || missing == ManifestPipelineSkipped || missing == 0) return {};
			return {.queue = --missing == 0};
		case ManifestStage::Failed: {
			const int skipped = missing == ManifestPipelineSkipped ? -1 : 0;
			missing           = ManifestPipelineFailed;
			return {.skipped = skipped};
		}
		case ManifestStage::Refused:
			if (missing == ManifestPipelineFailed || missing == ManifestPipelineSkipped) return {};
			missing = ManifestPipelineSkipped;
			return {.skipped = 1};
	}
	return {};
}

[[nodiscard]] inline bool ManifestPipelineUnresolved(uint8_t missing) {
	return missing != 0 && missing != ManifestPipelineSkipped;
}

enum class ManifestWant { Unknown, Held, Promoted };

// The admission class a manifest job asks for. A promoted job is the one the
// title waits for: it must take the driver slot kept free for it instead of
// the demand path, because the demand path yields to a promoted waiter (and a
// promoted job announcing itself would otherwise refuse itself forever).
enum class ManifestAdmitClass : uint8_t { Background, Foreground, Demand, Promoted, Optimization };

[[nodiscard]] constexpr ManifestAdmitClass ManifestAdmitClassFor(bool optimization, bool promoted, bool demand,
                                                                 bool foreground) {
	if (optimization) return ManifestAdmitClass::Optimization;
	if (promoted) return ManifestAdmitClass::Promoted;
	if (demand) return ManifestAdmitClass::Demand;
	if (foreground) return ManifestAdmitClass::Foreground;
	return ManifestAdmitClass::Background;
}

template <class Key, class Hash = std::hash<Key>>
class ManifestPromotion {
public:
	// Returns true when an older entry was wanted and has now been replaced.
	bool Begin(const Key& key) {
		const bool ended = End(key);
		m_held.emplace(key, Entry {});
		return ended;
	}

	void Compile(const Key& key) {
		if (const auto found = m_held.find(key); found != m_held.end()) found->second.compiling = true;
	}

	ManifestWant Ask(const Key& key) {
		const auto found = m_held.find(key);
		if (found == m_held.end()) return ManifestWant::Unknown;
		if (std::exchange(found->second.wanted, true)) return ManifestWant::Held;
		++m_wanted;
		return ManifestWant::Promoted;
	}

	[[nodiscard]] bool Wanted(const Key& key) const {
		const auto found = m_held.find(key);
		return found != m_held.end() && found->second.wanted;
	}

	[[nodiscard]] bool Holds(const Key& key) const { return m_held.contains(key); }

	[[nodiscard]] bool Compiling(const Key& key) const {
		const auto found = m_held.find(key);
		return found != m_held.end() && found->second.compiling;
	}

	// Returns true when the entry being ended was wanted by a title dispatch.
	bool End(const Key& key) {
		const auto found = m_held.find(key);
		if (found == m_held.end()) return false;
		const bool wanted = found->second.wanted;
		if (wanted) --m_wanted;
		m_held.erase(found);
		return wanted;
	}

	[[nodiscard]] std::size_t Held() const { return m_held.size(); }
	[[nodiscard]] std::size_t WantedCount() const { return m_wanted; }

private:
	struct Entry {
		bool wanted    = false;
		bool compiling = false;
	};
	std::unordered_map<Key, Entry, Hash> m_held;
	std::size_t                          m_wanted = 0;
};

template <class Job>
class ManifestCompileQueue {
public:
	ManifestCompileQueue(uint32_t background, uint32_t promoted): m_background(background), m_promoted(promoted) {}

	void SetWorkers(uint32_t workers) { m_workers = std::max(1u, workers); }

	void Push(Job job) { m_jobs.push_back(std::move(job)); }

	template <class Wanted>
	[[nodiscard]] std::optional<size_t> NextWanted(bool any_wanted, Wanted&& wanted) const {
		if (any_wanted && m_running < BackgroundLimit() + m_promoted) {
			for (size_t i = 0; i < m_jobs.size(); ++i) {
				if (wanted(m_jobs[i])) return i;
			}
		}
		return std::nullopt;
	}

	[[nodiscard]] std::optional<size_t> NextBackground(bool uncapped = false) const {
		if (!m_jobs.empty() && (uncapped || m_running < BackgroundLimit())) return size_t {0};
		return std::nullopt;
	}

	template <class Wanted>
	[[nodiscard]] std::optional<size_t> Next(bool any_wanted, Wanted&& wanted) const {
		if (const auto promoted = NextWanted(any_wanted, std::forward<Wanted>(wanted))) return promoted;
		return NextBackground();
	}

	[[nodiscard]] std::optional<size_t> Front() const {
		return m_jobs.empty() ? std::nullopt : std::optional<size_t> {0};
	}

	Job Take(size_t index) {
		auto job = std::move(m_jobs[index]);
		m_jobs.erase(m_jobs.begin() + static_cast<std::ptrdiff_t>(index));
		++m_running;
		return job;
	}

	template <class Matches>
	[[nodiscard]] std::optional<Job> Steal(Matches&& matches) {
		for (size_t i = 0; i < m_jobs.size(); ++i) {
			if (matches(m_jobs[i])) {
				auto job = std::move(m_jobs[i]);
				m_jobs.erase(m_jobs.begin() + static_cast<std::ptrdiff_t>(i));
				return job;
			}
		}
		return std::nullopt;
	}

	template <class Matches>
	[[nodiscard]] bool Any(Matches&& matches) const {
		for (const auto& job: m_jobs) {
			if (matches(job)) return true;
		}
		return false;
	}

	void Done() {
		if (m_running != 0) --m_running;
	}

	[[nodiscard]] uint32_t BackgroundLimit() const {
		return std::max(1u, std::min(m_background, m_workers > 1 ? m_workers - 1 : 1u));
	}
	[[nodiscard]] bool     Empty() const { return m_jobs.empty(); }
	[[nodiscard]] size_t   Size() const { return m_jobs.size(); }
	[[nodiscard]] uint32_t Running() const { return m_running; }

private:
	std::deque<Job> m_jobs;
	uint32_t        m_background;
	uint32_t        m_promoted;
	uint32_t        m_workers = 1;
	uint32_t        m_running = 0;
};

struct ManifestStartupWait {
	using Clock = std::chrono::steady_clock;

	ManifestStartupWait(Clock::time_point now, std::chrono::seconds maximum)
	    : limit(now + maximum), last_progress(now) {}

	[[nodiscard]] Clock::time_point Deadline() const {
		return std::min(limit, last_progress + std::chrono::seconds(120));
	}

	[[nodiscard]] std::string_view ReleaseReason(Clock::time_point now) const {
		if (now >= limit) return "timed out";
		if (now >= Deadline()) return "stalled";
		return {};
	}

	Clock::time_point limit;
	Clock::time_point last_progress;
};

}
