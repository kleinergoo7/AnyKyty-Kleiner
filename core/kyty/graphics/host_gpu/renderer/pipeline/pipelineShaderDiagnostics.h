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
enum class PipelineWorkSource : uint8_t { Title, Startup, Promoted };
void        SetPipelineWorkSource(PipelineWorkSource source);
const char* PipelineWorkSourceName();
void LogShaderVariantBuild(const char* stage, uint64_t shader_hash, uint32_t user_data_count,
                           const std::vector<uint32_t>& static_state, uint32_t push_data_cursor,
                           const ShaderModule& module);
#endif

}
