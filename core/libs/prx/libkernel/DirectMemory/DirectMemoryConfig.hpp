#ifndef CORE_LIBS_PRX_LIBKERNEL_DIRECTMEMORY_DIRECTMEMORYCONFIG_HPP
#define CORE_LIBS_PRX_LIBKERNEL_DIRECTMEMORY_DIRECTMEMORYCONFIG_HPP

#include <cstddef>
#include <cstdint>
#include <string_view>

// Pure policy helpers for the guest-visible direct-memory ceiling.
//
// They live in their own header so the range checks can be tested without a
// guest, a device or the rest of libkernel. The environment variable only
// lowers the ceiling that the title sees; the host backing file and the second
// guest view keep their compile-time size so untouched pages still cost no
// memory.
namespace Kyty::DirectMemoryConfig {

inline constexpr std::uint64_t DefaultDirectMemoryMib = 13824;
inline constexpr std::uint64_t MinimumDirectMemoryMib = 16;
// The only direct-memory ceiling proven with this title is 12438 MiB
// (GAME_MEMORY_SIZE - the 298 MiB flexible setting). 11264 MiB made the guest
// assert during early startup. Lower values need KYTY_DIRECT_MEMORY_ALLOW_UNSAFE=1.
inline constexpr std::uint64_t SafeDirectMemoryMib = 12438;

struct CapDecision {
	bool          configured = false; // the variable was set (even if invalid)
	bool          accepted   = false; // the value passed validation
	std::uint64_t mib        = 0;
};

// Parses KYTY_DIRECT_MEMORY_MB. An unset or empty value is reported as
// configured == false. Anything other than a plain decimal integer in
// [MinimumDirectMemoryMib, maximum_mib] is reported as configured but not
// accepted so the caller can log the exact reason and keep the default.
[[nodiscard]] inline constexpr CapDecision DecideDirectMemoryCap(std::string_view text,
                                                                 std::uint64_t  maximum_mib,
                                                                 std::uint64_t  minimum_mib = MinimumDirectMemoryMib) {
	CapDecision decision;
	if (text.empty()) return decision;
	decision.configured = true;
	if (maximum_mib < minimum_mib || minimum_mib < MinimumDirectMemoryMib) return decision;

	std::uint64_t value  = 0;
	bool          digits = false;
	for (char character: text) {
		if (character < '0' || character > '9') return decision;
		digits = true;
		const auto digit = static_cast<std::uint64_t>(character - '0');
		if (value > (UINT64_MAX - digit) / 10) return decision;
		value = value * 10 + digit;
	}
	if (!digits || value < minimum_mib || value > maximum_mib) return decision;
	decision.accepted = true;
	decision.mib      = value;
	return decision;
}

// Applies an accepted cap to a configured guest-visible size. The result is
// rounded down to a PS5 page (caps are whole MiB, so this only matters when the
// caller passes a non-page-aligned size). The cap can only lower the ceiling.
[[nodiscard]] inline constexpr std::uint64_t ApplyDirectMemoryCap(std::uint64_t configured_bytes,
                                                                  std::uint64_t cap_mib,
                                                                  std::uint64_t page_bytes) {
	const auto cap_bytes = cap_mib << 20u;
	auto       result    = configured_bytes < cap_bytes ? configured_bytes : cap_bytes;
	if (page_bytes != 0) result &= ~(page_bytes - 1);
	return result;
}

} // namespace Kyty::DirectMemoryConfig

#endif
