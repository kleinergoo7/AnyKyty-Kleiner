#ifndef KYTY_FOREGROUND_COMPILE_H
#define KYTY_FOREGROUND_COMPILE_H

#include <atomic>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>
#include <utility>

namespace Libs::Graphics {

class ForegroundCompile {
public:
	~ForegroundCompile() { Join(); }

	template <class Function>
	bool Run(Function&& compile) {
		std::lock_guard caller(m_caller);
		std::unique_lock lock(m_mutex);
		if (Cancelled()) return false;
		if (!m_thread.joinable()) m_thread = std::thread([this] { Work(); });
		m_job = std::packaged_task<void()>(std::forward<Function>(compile));
		auto finished = m_job.get_future();
		m_finished = false;
		m_changed.notify_all();
		m_changed.wait(lock, [this] { return m_finished || Cancelled(); });
		if (Cancelled()) return false;
		finished.get();
		return true;
	}

	bool Cancelled() const { return m_cancelled.load(std::memory_order_acquire); }

	void Cancel() {
		{
			std::lock_guard lock(m_mutex);
			m_cancelled.store(true, std::memory_order_release);
		}
		m_changed.notify_all();
	}

	void Join() {
		Cancel();
		if (m_thread.joinable()) m_thread.join();
	}

private:
	void Work() {
		std::unique_lock lock(m_mutex);
		for (;;) {
			m_changed.wait(lock, [this] { return m_job.valid() || Cancelled(); });
			if (Cancelled()) return;
			auto job = std::move(m_job);
			lock.unlock();
			job();
			lock.lock();
			m_finished = true;
			m_changed.notify_all();
		}
	}

	std::mutex m_caller;
	std::mutex m_mutex;
	std::condition_variable m_changed;
	std::packaged_task<void()> m_job;
	std::thread m_thread;
	std::atomic<bool> m_cancelled{false};
	bool m_finished = false;
};

}

#endif
