#pragma once

#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"

namespace Libs::Graphics {

struct ManifestModule;

struct LinkedComputeCacheKey {
	std::filesystem::path path;
	std::vector<uint8_t> bytes;
};

struct LinkedComputeCacheEntry {
	ShaderRecompiler::IR::ResourcePlan plan;
	ShaderModule module;
	std::vector<uint32_t> spirv;
};

[[nodiscard]] ShaderBvh DecodedShaderBvh(const ShaderRecompiler::Decoder::Program& decoded) noexcept;
[[nodiscard]] std::vector<uint8_t> EncodeLinkedComputeCacheKey(
    std::span<const uint8_t> header, const ManifestModule& record, const ShaderProgramKey& program,
    const ShaderRecompiler::CompileOptions& options, std::span<const uint32_t> caller, bool runtime_stride,
    ShaderBvh bvh, uint32_t max_per_stage_samplers, uint32_t max_descriptor_set_samplers,
    bool breadcrumbs_per_op);
[[nodiscard]] LinkedComputeCacheKey MakeLinkedComputeCacheKey(
    const GraphicContext& graphics, const ManifestModule& record, const ShaderProgramKey& program,
    const ShaderRecompiler::CompileOptions& options, std::span<const uint32_t> caller, bool runtime_stride,
    ShaderBvh bvh);
[[nodiscard]] std::optional<LinkedComputeCacheEntry> ReadLinkedComputeCache(
    const LinkedComputeCacheKey& cache, const ManifestModule& record, const ShaderProgramKey& program,
    const ShaderRecompiler::CompileOptions& options);
[[nodiscard]] bool WriteLinkedComputeCache(const LinkedComputeCacheKey& cache,
                                            const ShaderRecompiler::IR::ResourcePlan& plan,
                                            const ShaderModule& module, const std::vector<uint32_t>& spirv);

}
