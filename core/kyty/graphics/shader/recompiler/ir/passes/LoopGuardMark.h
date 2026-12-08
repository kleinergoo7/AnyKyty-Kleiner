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
static_assert(LoopGuardLimitDword < BufferCache::HACK_MARK_DWORDS,
              "the loop-guard stage and limit dwords must fit the mark entry");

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
