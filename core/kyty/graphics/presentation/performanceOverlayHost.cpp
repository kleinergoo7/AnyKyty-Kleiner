#include "graphics/presentation/performanceOverlayHost.h"

#include "graphics/presentation/performanceOverlay.h"
#include "common/threads.h"
#include "graphics/host_gpu/graphicContext.h"
#include "gpu_blit_shaders/gpu_imgui_hdr_spv.h"
#include "imgui.h"
#include "imgui_impl_vulkan.h"

#include <cstdio>
#include <mutex>

namespace Libs::Graphics {

namespace {

ImGuiContext*    g_context = nullptr;
GraphicContext*  g_graphics = nullptr;
bool             g_vulkan = false;

PFN_vkVoidFunction LoadVulkanFunction(const char* name, void* user_data) {
	auto& graphics = *static_cast<GraphicContext*>(user_data);
	return graphics.instance.getProcAddr(name);
}

void CheckVulkanResult(VkResult result) {
	if (result != VK_SUCCESS) std::fprintf(stderr, "[performance-overlay] Vulkan result %d\n", static_cast<int>(result));
}

bool EnsureContext() {
	if (g_context != nullptr) {
		ImGui::SetCurrentContext(g_context);
		return true;
	}
	IMGUI_CHECKVERSION();
	g_context = ImGui::CreateContext();
	if (g_context == nullptr) return false;
	ImGui::SetCurrentContext(g_context);
	auto& io       = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.LogFilename = nullptr;
	ImGui::StyleColorsDark();
	return true;
}

bool EnsureVulkan(GraphicContext& graphics, vk::Format format, uint32_t image_count) {
	if (g_vulkan) return true;
	if (image_count < 2) return false;
	if (!ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_3, LoadVulkanFunction, &graphics)) return false;
	const VkFormat color_format = static_cast<VkFormat>(format);
	ImGui_ImplVulkan_InitInfo info {};
	info.ApiVersion                   = VK_API_VERSION_1_3;
	info.Instance                     = static_cast<VkInstance>(graphics.instance);
	info.PhysicalDevice               = static_cast<VkPhysicalDevice>(graphics.physical_device);
	info.Device                       = static_cast<VkDevice>(graphics.device);
	info.QueueFamily                  = graphics.queue_family;
	info.Queue                        = static_cast<VkQueue>(graphics.queue);
	info.DescriptorPoolSize           = IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE;
	info.MinImageCount                = image_count;
	info.ImageCount                   = image_count;
	info.UseDynamicRendering          = true;
	info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
	info.PipelineInfoMain.PipelineRenderingCreateInfo.sType =
	    VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
	info.PipelineInfoMain.PipelineRenderingCreateInfo.colorAttachmentCount    = 1;
	info.PipelineInfoMain.PipelineRenderingCreateInfo.pColorAttachmentFormats = &color_format;
	info.CheckVkResultFn = CheckVulkanResult;
	if (IsHdrSwapchainFormat(format)) {
		info.CustomShaderFragCreateInfo.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		info.CustomShaderFragCreateInfo.codeSize = sizeof(GPU_IMGUI_HDR_SPV);
		info.CustomShaderFragCreateInfo.pCode    = GPU_IMGUI_HDR_SPV;
	}
	if (!ImGui_ImplVulkan_Init(&info)) return false;
	g_graphics = &graphics;
	g_vulkan   = true;
	return true;
}

} // namespace

bool PerformanceOverlayPrepare(GraphicContext& graphics, vk::Extent2D extent, vk::Format format,
                               uint32_t image_count) {
	if (!PerformanceOverlayEnabled()) return false;
	if (!EnsureContext() || !EnsureVulkan(graphics, format, image_count)) return false;
	auto& io       = ImGui::GetIO();
	io.DisplaySize = {static_cast<float>(extent.width), static_cast<float>(extent.height)};
	io.DeltaTime   = 1.0f / 60.0f;
	ImGui_ImplVulkan_NewFrame();
	ImGui::NewFrame();
	DrawPerformanceOverlay(graphics, extent);
	ImGui::Render();
	return true;
}

void PerformanceOverlayRender(vk::CommandBuffer command) {
	if (!g_vulkan || g_graphics == nullptr) return;
	ImDrawData* draw_data = ImGui::GetDrawData();
	if (draw_data == nullptr) return;
	Common::LockGuard lock(g_graphics->queue_mutex);
	ImGui_ImplVulkan_RenderDrawData(draw_data, static_cast<VkCommandBuffer>(command));
}

void PerformanceOverlayRelease() {
	if (g_vulkan) {
		ImGui::SetCurrentContext(g_context);
		ImGui_ImplVulkan_Shutdown();
		g_vulkan = false;
	}
	if (g_context != nullptr) {
		ImGui::DestroyContext(g_context);
		g_context = nullptr;
	}
	g_graphics = nullptr;
}

} // namespace Libs::Graphics
