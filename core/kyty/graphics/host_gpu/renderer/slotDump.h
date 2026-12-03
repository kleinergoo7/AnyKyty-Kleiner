#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SLOTDUMP_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SLOTDUMP_H_

#include <cstdint>
#include <span>

namespace Libs::Graphics {
class RenderContext;
struct PreparedBindings;
struct RenderColorInfo;
struct ShaderModule;
}

namespace Libs::Graphics::SlotDump {

[[nodiscard]] bool On() noexcept;
void               AtFlip();
void BeforeDraw(RenderContext& context, const ShaderModule* ps, std::span<const uint32_t> user,
                std::span<const RenderColorInfo> colors);
void BeforeDispatch(RenderContext& context, const ShaderModule& module, const PreparedBindings& bindings,
                    std::span<const uint32_t> user);
void AfterDispatch(RenderContext& context, const ShaderModule& module, const PreparedBindings& bindings,
                   std::span<const uint32_t> user);

}

#endif
