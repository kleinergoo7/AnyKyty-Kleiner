#pragma once

#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::IR {

// KYTY_DIAG_COUNT_WORD is a non-capping observation aid. It records the guest
// start/bound pair of a loop whose comparison is `induction <= bound` (the shape
// of the 16,384-hit count loop) into the shader's hack-mark entry. It never
// rewrites the loop condition, its operands, or any guest value, and it is off
// by default. The mark entry is host-readable, so this stays independent of the
// GPU-readback capture stream.
struct CountWordSite {
	uint32_t block            = 0;
	uint32_t comparison_block = 0;
	uint32_t bound_pc         = 0;
	uint32_t source_pc        = 0;
	uint32_t resource         = UINT32_MAX;
	uint32_t descriptor_index = UINT32_MAX;
	uint32_t first_use_pc     = 0;
	uint32_t dimension        = 0;
	uint32_t format           = 0;
	bool     traced_image     = false;
	// True when the pass also added the producer-range validation
	// (bound/start <= 11) to the loop condition.
	bool     validated        = false;
};

struct CountWordDiagnostics {
	uint32_t                   sites = 0;
	uint32_t                   validated_sites = 0;
	std::vector<CountWordSite> details;
};

// Returns true when KYTY_DIAG_COUNT_WORD is set to a non-empty value other than
// "0". The environment is read once.
[[nodiscard]] bool CountWordDiagnosticsRequested();

// Validates every count-shaped `induction <= bound` loop in place (the consumer
// condition is ANDed with the producer range). Validation always runs. When
// `observe` is true it additionally inserts one CountWordMark per loop; when
// false the program is otherwise left byte-for-byte untouched. The loop
// comparison and all operands are only read, never modified.
CountWordDiagnostics InstrumentCountWordDiagnostics(Program& program, bool observe);

// The shader publishes ~start, which is nonzero whenever a count-word site ran.
// A zero dword is therefore "the site never executed", not a zero-valued word.
[[nodiscard]] constexpr bool CountWordMarkObserved(uint32_t not_start) {
	return not_start != 0u;
}

// The producer clamps both halves of the z=0 range word to <= 11 before packing
// (and the consumer record buffer is exactly 12*32 records). Any other half is
// invalid data, not a legitimate loop bound.
inline constexpr uint32_t CountWordMaxPlane = 11u;
[[nodiscard]] constexpr bool CountWordRangeValid(uint32_t low, uint32_t high) {
	return low <= CountWordMaxPlane && high <= CountWordMaxPlane;
}

// Pure formatting shared by the host notice and the unit test.
[[nodiscard]] std::string FormatCountWordDetail(uint32_t word, uint32_t not_start, uint32_t limit);
[[nodiscard]] const char* CountWordHackName();

} // namespace Libs::Graphics::ShaderRecompiler::IR
