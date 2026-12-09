#pragma once

#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"

#include <chrono>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Libs::Graphics {

void DumpShader(std::span<const uint32_t> words, const std::string& name);
void ValidateShaderSpirv(const char* stage, uint64_t shader_hash, const std::vector<uint32_t>& spirv,
                         bool maintenance8_enabled);
void NoteStoreRefused(ShaderType stage, uint64_t hash, const ShaderRecompiler::IR::EncodeFailure& failure);
#if defined(ANYPS5_KYTY)
void RecordPipelineDriverDuration(std::chrono::steady_clock::duration elapsed);
void LogDriverCompileSummary(std::string_view scope);
// Actual driver pipeline-create calls since process start. These are the
// compilations the manifest audit must not conflate with restored records.
// `title` is the blocking foreground path (the render thread); `startup` and
// `promoted` are manifest workers; `async` is an async pipeline worker.
struct DriverCompileCounts {
	uint64_t compute          = 0;
	uint64_t graphics         = 0;
	uint64_t graphics_library = 0;
	uint64_t graphics_link    = 0;
	uint64_t title            = 0;
	uint64_t startup          = 0;
	uint64_t promoted         = 0;
	uint64_t async            = 0;
	[[nodiscard]] uint64_t Total() const { return compute + graphics + graphics_library + graphics_link; }
	// Compilations that blocked the render thread rather than a pipeline worker.
	[[nodiscard]] uint64_t Foreground() const { return title; }
};
[[nodiscard]] DriverCompileCounts GetDriverCompileCounts();
enum class PipelineWorkSource : uint8_t { Title, Startup, Promoted, Async };
void        SetPipelineWorkSource(PipelineWorkSource source);
const char* PipelineWorkSourceName();
void LogShaderVariantBuild(const char* stage, uint64_t shader_hash, uint32_t user_data_count,
                           const std::vector<uint32_t>& static_state, uint32_t push_data_cursor,
                           const ShaderModule& module);
#endif

}
