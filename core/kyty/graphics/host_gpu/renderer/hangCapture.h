#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HANGCAPTURE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HANGCAPTURE_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace Libs::Graphics {
class CommandBuffer;
class RenderContext;
struct PreparedBindings;
struct RenderColorInfo;
struct ShaderModule;
}

namespace Libs::Graphics::HangCapture {

struct Plan {
	std::vector<uint64_t> programs;
	uint32_t              every  = 2;
	uint32_t              frames = 40;
};

[[nodiscard]] std::optional<Plan> Parse(std::string_view text);
[[nodiscard]] bool                Captured(const Plan& plan, uint32_t frame) noexcept;

struct DrawFacts {
	uint64_t   vs_hash         = 0;
	uint64_t   depth_address   = 0;
	uint32_t   index_count     = 0;
	uint32_t   instance_count  = 0;
	uint32_t   indirect_count  = 0;
	uint32_t   indirect_stride = 0;
	vk::Buffer args;
	uint64_t   args_offset     = 0;
	uint64_t   args_bytes      = 0;
	vk::Buffer count;
	uint64_t   count_offset    = 0;
	bool       indexed         = false;
	bool       mesh            = false;
};

[[nodiscard]] bool On() noexcept;
void               AtFlip();
void               BeforeDraw(RenderContext& context, CommandBuffer& buffer, const ShaderModule* ps, const PreparedBindings* pixel,
                              std::span<const uint32_t> user, std::span<const RenderColorInfo> colors, const DrawFacts& facts);
void               AfterDispatch(RenderContext& context, const ShaderModule& module, const PreparedBindings& bindings);

}

#endif
