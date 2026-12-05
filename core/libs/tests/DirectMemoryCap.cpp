#include "prx/libkernel/DirectMemory/DirectMemoryConfig.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <source_location>

using Kyty::DirectMemoryConfig::ApplyDirectMemoryCap;
using Kyty::DirectMemoryConfig::DecideDirectMemoryCap;
using Kyty::DirectMemoryConfig::MinimumDirectMemoryMib;
using Kyty::DirectMemoryConfig::SafeDirectMemoryMib;

namespace {

constexpr std::uint64_t MaxMib = 13824;
constexpr std::uint64_t Page   = 0x4000;

void Require(bool condition, std::source_location location = std::source_location::current()) {
	if (!condition) {
		std::fprintf(stderr, "direct memory cap check failed at %s:%u\n", location.file_name(),
		             static_cast<unsigned>(location.line()));
		std::abort();
	}
}

void CheckUnsetAndInvalid() {
	Require(!DecideDirectMemoryCap({}, MaxMib).configured);
	Require(!DecideDirectMemoryCap("", MaxMib).configured);
	for (const char* text: {"0", "15", "13825", "abc", "12x", "-5", " 1024", "1024 ", "99999999999999999999"}) {
		const auto decision = DecideDirectMemoryCap(text, MaxMib);
		Require(decision.configured);
		Require(!decision.accepted);
	}
	const auto minimum = DecideDirectMemoryCap("16", MaxMib);
	Require(minimum.configured && minimum.accepted && minimum.mib == 16);
	const auto maximum = DecideDirectMemoryCap("13824", MaxMib);
	Require(maximum.configured && maximum.accepted && maximum.mib == MaxMib);
	const auto smallerRange = DecideDirectMemoryCap("1025", 1024);
	Require(smallerRange.configured && !smallerRange.accepted);

	// 11264 MiB asserted early in the guest, so it stays behind the unsafe switch.
	Require(!DecideDirectMemoryCap("11264", MaxMib, SafeDirectMemoryMib).accepted);
	Require(!DecideDirectMemoryCap("12437", MaxMib, SafeDirectMemoryMib).accepted);
	const auto atFloor = DecideDirectMemoryCap("12438", MaxMib, SafeDirectMemoryMib);
	Require(atFloor.configured && atFloor.accepted && atFloor.mib == SafeDirectMemoryMib);
	const auto forced = DecideDirectMemoryCap("11264", MaxMib, MinimumDirectMemoryMib);
	Require(forced.configured && forced.accepted && forced.mib == 11264);
}

void CheckAppliedCap() {
	constexpr std::uint64_t configured = 12438ULL << 20;
	const auto cap = DecideDirectMemoryCap("11264", MaxMib);
	Require(cap.accepted);
	Require(ApplyDirectMemoryCap(configured, cap.mib, Page) == (11264ULL << 20));

	// A cap above the configured ceiling only lifts nothing.
	const auto larger = DecideDirectMemoryCap("13000", MaxMib);
	Require(ApplyDirectMemoryCap(configured, larger.mib, Page) == configured);

	// Page rounding only lowers, and the helper never invents a larger window.
	Require(ApplyDirectMemoryCap(Page + 1, 1, Page) == Page);
	Require(ApplyDirectMemoryCap(Page - 1, 1, Page) == 0);
	Require(ApplyDirectMemoryCap(100 * Page, 1, Page) == 64 * Page);
}

} // namespace

int main() {
	static_assert(MinimumDirectMemoryMib == 16);
	CheckUnsetAndInvalid();
	CheckAppliedCap();
	std::printf("direct memory cap: ok\n");
	return 0;
}
