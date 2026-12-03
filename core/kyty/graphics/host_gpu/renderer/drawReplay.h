#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWREPLAY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DRAWREPLAY_H_

#include <cstdint>
#include <span>

namespace Libs::Graphics {
class CommandBuffer;
class RenderContext;
struct PreparedBindings;
struct RenderColorInfo;
}

namespace Libs::Graphics::DrawReplay {

struct DrawFacts {
	uint64_t ps_hash        = 0;
	uint64_t vs_hash        = 0;
	uint64_t depth_address  = 0;
	uint32_t index_count    = 0;
	uint32_t instance_count = 0;
	uint32_t indirect_count = 0;
	bool     indexed        = false;
	bool     mesh           = false;
};

[[nodiscard]] bool On() noexcept;
void               AtFlip();
[[nodiscard]] bool Wanted(RenderContext& context, uint64_t ps_hash);
[[nodiscard]] bool BarrierFirst() noexcept;
void               Barrier(CommandBuffer& buffer);
void               AfterDraw(RenderContext& context, CommandBuffer& buffer, std::span<const RenderColorInfo> colors,
                             const PreparedBindings* pixel, const DrawFacts& facts, uint32_t pass);

}

#endif
