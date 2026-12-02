#ifndef TOOLS_PRECACHE_COMPUTEPREPARE_H_
#define TOOLS_PRECACHE_COMPUTEPREPARE_H_

#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Libs::Graphics {

struct ComputeHeader {
	uint32_t threads[3] {};
	uint32_t rsrc1    = 0;
	uint32_t rsrc2    = 0;
	uint32_t modifier = 0;
	uint32_t scratch  = 0;
};

struct PreparedComputeRecipe {
	std::vector<ManifestModule> modules;
	std::vector<uint8_t>        recorded;
	std::string                 refusal;
};

[[nodiscard]] ShaderComputeInputInfo ComputeHeaderInput(const ComputeHeader& header);
[[nodiscard]] bool SameComputeHeader(const ShaderComputeInputInfo& recorded, const ShaderComputeInputInfo& header);
[[nodiscard]] PreparedComputeRecipe PrepareComputeModules(uint64_t hash, std::span<const uint32_t> code,
                                                          const ComputeHeader&            header,
                                                          std::span<const ManifestModule> recorded,
                                                          std::span<const std::span<const uint32_t>> functions = {});

}

#endif
