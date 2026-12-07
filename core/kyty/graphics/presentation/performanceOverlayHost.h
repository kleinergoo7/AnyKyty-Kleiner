#pragma once

#include "graphics/host_gpu/vulkanCommon.h"

namespace Libs::Graphics {

struct GraphicContext;

// Host glue for the KytyPS5 performance overlay. The panel itself is the upstream
// graphics/presentation/performanceOverlay.cpp; this only owns the ImGui context and the Vulkan backend.
[[nodiscard]] bool PerformanceOverlayPrepare(GraphicContext& graphics, vk::Extent2D extent, vk::Format format,
                                             uint32_t image_count);
void               PerformanceOverlayRender(vk::CommandBuffer command);
void               PerformanceOverlayRelease();

} // namespace Libs::Graphics
