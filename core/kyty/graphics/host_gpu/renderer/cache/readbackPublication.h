#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_READBACKPUBLICATION_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_READBACKPUBLICATION_H_

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace Libs::Graphics {

class ReadbackPublication {
public:
	struct Request {
		Request(uint64_t begin, uint64_t end, std::vector<uint64_t> followers = {})
		    : begin(begin), end(end), follower_pages(std::move(followers)) {}

		const uint64_t          begin, end;
		std::vector<uint64_t>   follower_pages;
		std::atomic<bool>       copied {false};
		std::atomic<bool>       released {false};
	};

	using Ticket = std::shared_ptr<Request>;

	// std::atomic<std::shared_ptr<T>> (C++20) is implemented by libstdc++ and
	// MSVC but not by libc++: with libc++ the primary std::atomic<T> template
	// is selected and rejects the non-trivially-copyable shared_ptr. This
	// wrapper provides the same store/load/compare-exchange API with identical
	// observable semantics (the mutex is strictly stronger than the requested
	// orderings), so the Kyty core builds with either standard library,
	// including the llvm-mingw libc++ Windows build.
	class AtomicTicket {
	public:
		void store(Ticket value, std::memory_order = std::memory_order_seq_cst) {
			std::lock_guard lock(m_mutex);
			m_value = std::move(value);
		}

		[[nodiscard]] Ticket load(std::memory_order = std::memory_order_seq_cst) const {
			std::lock_guard lock(m_mutex);
			return m_value;
		}

		bool compare_exchange_strong(Ticket& expected, Ticket desired) {
			std::lock_guard lock(m_mutex);
			if (m_value == expected) {
				m_value = std::move(desired);
				return true;
			}
			expected = m_value;
			return false;
		}

	private:
		mutable std::mutex m_mutex;
		Ticket             m_value;
	};

	Ticket Begin(uint64_t begin, uint64_t end, std::vector<uint64_t> followers = {}) {
		auto request = std::make_shared<Request>(begin, end, std::move(followers));
		m_current.store(request, std::memory_order_release);
		return request;
	}

	[[nodiscard]] Ticket Find(uint64_t page) const {
		auto request = m_current.load(std::memory_order_acquire);
		if (!request) return nullptr;
		if ((request->begin <= page && page < request->end) ||
		    (!request->follower_pages.empty() &&
		     std::find(request->follower_pages.begin(), request->follower_pages.end(), page) !=
		         request->follower_pages.end())) {
			return request;
		}
		return nullptr;
	}

	static void Wait(const Ticket& request) {
		request->released.wait(false, std::memory_order_acquire);
	}

	void Finish(const Ticket& request) {
		auto expected = request;
		m_current.compare_exchange_strong(expected, nullptr);
		request->released.store(true, std::memory_order_release);
		request->released.notify_all();
	}

private:
	AtomicTicket m_current;
};

}

#endif
