#ifndef KYTY_FOREGROUND_COMPILE_H
#define KYTY_FOREGROUND_COMPILE_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace Libs::Graphics {

template <class Result>
class ForegroundCompile {
public:
	ForegroundCompile()                                    = default;
	ForegroundCompile(const ForegroundCompile&)            = delete;
	ForegroundCompile& operator=(const ForegroundCompile&) = delete;
	~ForegroundCompile() { Join(); }

	template <class Function>
	std::optional<Result> Run(Function&& compile) {
		auto job     = std::make_shared<Job>();
		job->compile = std::forward<Function>(compile);
		std::unique_lock lock(m_mutex);
		if (Cancelled()) return std::nullopt;
		m_queue.push_back(job);
		if (m_idle >= m_queue.size()) {
			m_changed.notify_all();
		} else {
			++m_active_workers;
			m_workers.emplace_back([this] { Work(); });
		}
		m_changed.wait(lock, [&] { return job->finished || Cancelled(); });
		if (!job->finished) {
			job->abandoned = true;
			return std::nullopt;
		}
		if (job->error) std::rethrow_exception(job->error);
		return std::move(job->result);
	}

	[[nodiscard]] bool Cancelled() const { return m_cancelled.load(std::memory_order_acquire); }

	void Cancel() {
		{
			std::lock_guard lock(m_mutex);
			m_cancelled.store(true, std::memory_order_release);
		}
		m_changed.notify_all();
	}

	void Join() {
		Cancel();
		std::vector<std::thread> workers;
		{
			std::lock_guard lock(m_mutex);
			workers = std::move(m_workers);
		}
		for (auto& worker: workers) {
			if (worker.joinable()) worker.join();
		}
	}

	[[nodiscard]] bool JoinUntil(std::chrono::steady_clock::time_point deadline) {
		Cancel();
		{
			std::unique_lock lock(m_mutex);
			if (!m_changed.wait_until(lock, deadline, [this] { return m_active_workers == 0; })) {
				return false;
			}
		}
		Join();
		return true;
	}

	std::vector<Result> TakeAbandoned() {
		std::lock_guard lock(m_mutex);
		return std::exchange(m_abandoned, {});
	}

	[[nodiscard]] std::size_t Workers() {
		std::lock_guard lock(m_mutex);
		return m_workers.size();
	}

private:
	struct Job {
		std::function<Result()> compile;
		std::optional<Result>   result;
		std::exception_ptr      error;
		bool                    finished  = false;
		bool                    abandoned = false;
	};

	void Work() {
		struct ActiveGuard {
			ForegroundCompile& owner;
			~ActiveGuard() {
				{
					std::lock_guard guard_lock(owner.m_mutex);
					--owner.m_active_workers;
				}
				owner.m_changed.notify_all();
			}
		};
		const ActiveGuard active_guard {*this};
		std::unique_lock lock(m_mutex);
		for (;;) {
			m_idle++;
			m_changed.wait(lock, [this] { return !m_queue.empty() || Cancelled(); });
			m_idle--;
			if (Cancelled()) return;
			auto job = std::move(m_queue.front());
			m_queue.pop_front();
			lock.unlock();
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
			try {
				job->result.emplace(job->compile());
			} catch (...) {
				job->error = std::current_exception();
			}
#else
			job->result.emplace(job->compile());
#endif
			job->compile = nullptr;
			lock.lock();
			job->finished = true;
			if (job->abandoned && job->result) m_abandoned.push_back(std::move(*job->result));
			m_changed.notify_all();
		}
	}

	std::mutex                        m_mutex;
	std::condition_variable           m_changed;
	std::deque<std::shared_ptr<Job>>  m_queue;
	std::vector<std::thread>          m_workers;
	std::vector<Result>               m_abandoned;
	std::size_t                       m_idle = 0;
	std::size_t                       m_active_workers = 0;
	std::atomic<bool>                 m_cancelled {false};
};

}

#endif
