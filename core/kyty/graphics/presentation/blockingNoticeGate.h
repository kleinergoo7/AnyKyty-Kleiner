#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_BLOCKINGNOTICEGATE_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_BLOCKINGNOTICEGATE_H_

#include "graphics/presentation/precompileNotice.h"

#include <chrono>
#include <cstdint>
#include <optional>

namespace Libs::Graphics {

struct BlockingWait {
	uint32_t                              threads = 0;
	std::chrono::steady_clock::time_point since;
	uint64_t                              hash = 0;
	std::chrono::steady_clock::time_point hash_since;
	const char*                           cause = nullptr;
	const char*                           why   = nullptr;
};

class BlockingNoticeGate {
public:
	using Clock = std::chrono::steady_clock;

	static constexpr auto ShownAfter = std::chrono::milliseconds(500);
	static constexpr auto Linger     = std::chrono::seconds(1);

	[[nodiscard]] std::optional<PrecompileNotice> Update(Clock::time_point now, const BlockingWait& wait) {
		const auto seconds = [](Clock::duration span) {
			return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(span).count());
		};
		if (wait.threads != 0) {
			if (!m_active && now - wait.since < ShownAfter) return std::nullopt;
			m_active       = true;
			m_last_blocked = now;
			m_last         = PrecompileNotice {.visible         = true,
			                                   .waiting_threads = wait.threads,
			                                   .seconds         = seconds(now - wait.since),
			                                   .waiting_hash    = wait.hash,
			                                   .hash_seconds    = wait.hash != 0 ? seconds(now - wait.hash_since) : 0u,
			                                   .cause           = wait.cause,
			                                   .why             = wait.why};
			return m_last;
		}
		if (!m_active) return std::nullopt;
		if (now - m_last_blocked >= Linger) {
			m_active = false;
			return std::nullopt;
		}
		m_last.waiting_threads = 0;
		return m_last;
	}

	[[nodiscard]] bool Active() const { return m_active; }
	[[nodiscard]] Clock::time_point LastBlocked() const { return m_last_blocked; }

private:
	bool                m_active = false;
	Clock::time_point   m_last_blocked;
	PrecompileNotice    m_last;
};

}

#endif
