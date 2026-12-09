#pragma once

#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/shader/shader.h"

#include <cstdint>

namespace Libs::Graphics::ShaderRecompiler::IR {

// A loop-guard mark normally only counts the lanes it stopped. The compiled
// shader also records which stage it belongs to and the configured iteration
// limit, so the host notice can name the real stage and cap instead of a
// hard-coded "compute"/1,048,576 label. Both dwords live in the free tail of
// the same 16-dword mark entry the count uses.
inline constexpr uint32_t LoopGuardStageDword = BufferCache::HACK_MARK_ORACLE_WAVES + 1u;
inline constexpr uint32_t LoopGuardLimitDword = BufferCache::HACK_MARK_ORACLE_WAVES + 2u;
// KYTY_DIAG_COUNT_WORD uses the two remaining free dwords of the same entry:
// the packed start/bound pair (high16 = bound, low16 = start) is published with
// an atomic max, and ~start is published with an atomic max (so its high bits
// also serve as the "diagnostic present" flag). They do not overlap the loop
// guard's stage/limit or any ray-tracing counter.
inline constexpr uint32_t LoopGuardWordDword  = BufferCache::HACK_MARK_ORACLE_WAVES + 3u;
inline constexpr uint32_t LoopGuardStartDword = BufferCache::HACK_MARK_ORACLE_WAVES + 4u;
static_assert(LoopGuardStartDword < BufferCache::HACK_MARK_DWORDS,
              "the loop-guard stage, limit, and count-word dwords must fit the mark entry");

[[nodiscard]] constexpr const char* LoopGuardStageText(ShaderType stage) {
	switch (stage) {
		case ShaderType::Compute: return "compute";
		case ShaderType::Pixel: return "pixel";
		case ShaderType::Vertex: return "vertex";
		case ShaderType::Mesh: return "mesh";
		case ShaderType::Local: return "local";
		case ShaderType::TessellationControl: return "tessellation control";
		case ShaderType::TessellationEvaluation: return "tessellation evaluation";
		default: return "unknown-stage";
	}
}

// The returned pointer is a string literal, so HackNotice::Report can keep it
// in its table for the lifetime of the process.
[[nodiscard]] constexpr const char* LoopGuardHackName(ShaderType stage) {
	switch (stage) {
		case ShaderType::Compute: return "compute loop left by the loop guard";
		case ShaderType::Pixel: return "pixel loop left by the loop guard";
		case ShaderType::Vertex: return "vertex loop left by the loop guard";
		case ShaderType::Mesh: return "mesh loop left by the loop guard";
		case ShaderType::Local: return "local loop left by the loop guard";
		case ShaderType::TessellationControl: return "hull loop left by the loop guard";
		case ShaderType::TessellationEvaluation: return "domain loop left by the loop guard";
		default: return "loop left by the loop guard";
	}
}

}
