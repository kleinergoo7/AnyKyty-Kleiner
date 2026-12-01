#pragma once

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Libs::Graphics {

template <size_t StripeCount = 256>
class BinaryCaptureGate {
	static_assert(StripeCount != 0);

	struct PathHash {
		size_t operator()(const std::filesystem::path& path) const noexcept {
			return std::filesystem::hash_value(path);
		}
	};

	struct Stripe {
		std::mutex                                                    mutex;
		std::condition_variable                                       cv;
		std::unordered_map<std::filesystem::path, uint64_t, PathHash> generations;
		std::unordered_set<std::filesystem::path, PathHash>           in_flight;
	};

	static uint64_t LookupGenerationLocked(const Stripe& stripe, const std::filesystem::path& path) {
		const auto found = stripe.generations.find(path);
		return found == stripe.generations.end() ? 0 : found->second;
	}

	Stripe& StripeFor(const std::filesystem::path& path) {
		return m_stripes[std::filesystem::hash_value(path) % m_stripes.size()];
	}

	std::array<Stripe, StripeCount> m_stripes;

public:
	class CaptureLease {
	public:
		CaptureLease(const CaptureLease&)            = delete;
		CaptureLease& operator=(const CaptureLease&) = delete;
		CaptureLease& operator=(CaptureLease&&)      = delete;

		CaptureLease(CaptureLease&& other) noexcept
		    : m_stripe(std::exchange(other.m_stripe, nullptr)),
		      m_path(std::move(other.m_path)),
		      m_generation(other.m_generation),
		      m_waited_published(other.m_waited_published) {}

		~CaptureLease() { Finish(false); }

		[[nodiscard]] uint64_t Generation() const noexcept { return m_generation; }
		[[nodiscard]] bool     WaitedPublished() const noexcept { return m_waited_published; }

		void Finish(bool published) {
			if (m_stripe == nullptr) return;
			auto* stripe = std::exchange(m_stripe, nullptr);
			{
				const std::lock_guard lock(stripe->mutex);
				if (published) {
					auto [it, inserted] = stripe->generations.try_emplace(m_path, 0u);
					++it->second;
				}
				stripe->in_flight.erase(m_path);
			}
			stripe->cv.notify_all();
		}

	private:
		friend class BinaryCaptureGate;

		CaptureLease(Stripe& stripe, std::filesystem::path path, uint64_t generation, bool waited_published)
		    : m_stripe(&stripe),
		      m_path(std::move(path)),
		      m_generation(generation),
		      m_waited_published(waited_published) {}

		Stripe*               m_stripe = nullptr;
		std::filesystem::path m_path;
		uint64_t              m_generation       = 0;
		bool                  m_waited_published = false;
	};

	uint64_t Generation(const std::filesystem::path& path) {
		auto& stripe = StripeFor(path);
		const std::lock_guard lock(stripe.mutex);
		return LookupGenerationLocked(stripe, path);
	}

	CaptureLease AcquireCapture(const std::filesystem::path& path) {
		auto& stripe = StripeFor(path);
		std::unique_lock lock(stripe.mutex);
		const uint64_t before = LookupGenerationLocked(stripe, path);
		bool           waited = false;
		while (stripe.in_flight.contains(path)) {
			waited = true;
			stripe.cv.wait(lock);
		}
		const uint64_t        after      = LookupGenerationLocked(stripe, path);
		std::filesystem::path lease_path = path;
		stripe.in_flight.insert(path);
		return {stripe, std::move(lease_path), after, waited && after != before};
	}
};

}
