#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineLibrary.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using namespace Libs::Graphics;

constexpr const char* Name = "kyty_shim_gpl_multisample_fragment";

constexpr std::array<uint32_t, 216> TriangleVertexSpirv {
	0x07230203u, 0x00010600u, 0x0008000bu, 0x00000027u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
	0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
	0x0007000fu, 0x00000000u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000du, 0x0000001au, 0x00030047u,
	0x0000000bu, 0x00000002u, 0x00050048u, 0x0000000bu, 0x00000000u, 0x0000000bu, 0x00000000u, 0x00050048u,
	0x0000000bu, 0x00000001u, 0x0000000bu, 0x00000001u, 0x00050048u, 0x0000000bu, 0x00000002u, 0x0000000bu,
	0x00000003u, 0x00050048u, 0x0000000bu, 0x00000003u, 0x0000000bu, 0x00000004u, 0x00040047u, 0x0000001au,
	0x0000000bu, 0x0000002au, 0x00030047u, 0x0000001du, 0x00000018u, 0x00020013u, 0x00000002u, 0x00030021u,
	0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u,
	0x00000004u, 0x00040015u, 0x00000008u, 0x00000020u, 0x00000000u, 0x0004002bu, 0x00000008u, 0x00000009u,
	0x00000001u, 0x0004001cu, 0x0000000au, 0x00000006u, 0x00000009u, 0x0006001eu, 0x0000000bu, 0x00000007u,
	0x00000006u, 0x0000000au, 0x0000000au, 0x00040020u, 0x0000000cu, 0x00000003u, 0x0000000bu, 0x0004003bu,
	0x0000000cu, 0x0000000du, 0x00000003u, 0x00040015u, 0x0000000eu, 0x00000020u, 0x00000001u, 0x0004002bu,
	0x0000000eu, 0x0000000fu, 0x00000000u, 0x00040017u, 0x00000010u, 0x00000006u, 0x00000002u, 0x0004002bu,
	0x00000008u, 0x00000011u, 0x00000003u, 0x0004001cu, 0x00000012u, 0x00000010u, 0x00000011u, 0x0004002bu,
	0x00000006u, 0x00000013u, 0xbf800000u, 0x0005002cu, 0x00000010u, 0x00000014u, 0x00000013u, 0x00000013u,
	0x0004002bu, 0x00000006u, 0x00000015u, 0x3f800000u, 0x0005002cu, 0x00000010u, 0x00000016u, 0x00000015u,
	0x00000013u, 0x0005002cu, 0x00000010u, 0x00000017u, 0x00000013u, 0x00000015u, 0x0006002cu, 0x00000012u,
	0x00000018u, 0x00000014u, 0x00000016u, 0x00000017u, 0x00040020u, 0x00000019u, 0x00000001u, 0x0000000eu,
	0x0004003bu, 0x00000019u, 0x0000001au, 0x00000001u, 0x00040020u, 0x0000001cu, 0x00000007u, 0x00000012u,
	0x00040020u, 0x0000001eu, 0x00000007u, 0x00000010u, 0x0004002bu, 0x00000006u, 0x00000021u, 0x00000000u,
	0x00040020u, 0x00000025u, 0x00000003u, 0x00000007u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u,
	0x00000003u, 0x000200f8u, 0x00000005u, 0x0005003bu, 0x0000001cu, 0x0000001du, 0x00000007u, 0x00000018u,
	0x0004003du, 0x0000000eu, 0x0000001bu, 0x0000001au, 0x00050041u, 0x0000001eu, 0x0000001fu, 0x0000001du,
	0x0000001bu, 0x0004003du, 0x00000010u, 0x00000020u, 0x0000001fu, 0x00050051u, 0x00000006u, 0x00000022u,
	0x00000020u, 0x00000000u, 0x00050051u, 0x00000006u, 0x00000023u, 0x00000020u, 0x00000001u, 0x00070050u,
	0x00000007u, 0x00000024u, 0x00000022u, 0x00000023u, 0x00000021u, 0x00000015u, 0x00050041u, 0x00000025u,
	0x00000026u, 0x0000000du, 0x0000000fu, 0x0003003eu, 0x00000026u, 0x00000024u, 0x000100fdu, 0x00010038u,
};

constexpr std::array<uint32_t, 72> WhitePixelSpirv {
	0x07230203u, 0x00010600u, 0x0008000bu, 0x0000000cu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
	0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
	0x0006000fu, 0x00000004u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00000009u, 0x00030010u, 0x00000004u,
	0x00000007u, 0x00040047u, 0x00000009u, 0x0000001eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u,
	0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u,
	0x00000004u, 0x00040020u, 0x00000008u, 0x00000003u, 0x00000007u, 0x0004003bu, 0x00000008u, 0x00000009u,
	0x00000003u, 0x0004002bu, 0x00000006u, 0x0000000au, 0x3f800000u, 0x0007002cu, 0x00000007u, 0x0000000bu,
	0x0000000au, 0x0000000au, 0x0000000au, 0x0000000au, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u,
	0x00000003u, 0x000200f8u, 0x00000005u, 0x0003003eu, 0x00000009u, 0x0000000bu, 0x000100fdu, 0x00010038u,
};

struct FragmentLibrary {
	bool                  multisample_state = false;
	VkSampleCountFlagBits samples           = VK_SAMPLE_COUNT_1_BIT;
	bool                  sample_shading    = false;
};

struct LibrarySpy {
	std::mutex                   mutex;
	PFN_vkCreateGraphicsPipelines real = nullptr;
	std::vector<FragmentLibrary> fragments;
};

LibrarySpy g_spy;
uint32_t   g_validation_errors = 0;
std::string g_first_validation_error;

VKAPI_ATTR VkResult VKAPI_CALL SpyCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                                          const VkGraphicsPipelineCreateInfo* infos,
                                                          const VkAllocationCallbacks* allocator, VkPipeline* pipelines) {
	{
		std::lock_guard lock(g_spy.mutex);
		for (uint32_t i = 0; i < count; ++i) {
			for (const auto* next = static_cast<const VkBaseInStructure*>(infos[i].pNext); next != nullptr; next = next->pNext) {
				if (next->sType != VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) continue;
				const auto* library = reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT*>(next);
				if ((library->flags & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT) == 0) continue;
				const auto* state = infos[i].pMultisampleState;
				g_spy.fragments.push_back({state != nullptr, state != nullptr ? state->rasterizationSamples : VK_SAMPLE_COUNT_1_BIT,
				                           state != nullptr && state->sampleShadingEnable == VK_TRUE});
			}
		}
	}
	return g_spy.real(device, cache, count, infos, allocator, pipelines);
}

VKAPI_ATTR VkBool32 VKAPI_CALL ValidationMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                 VkDebugUtilsMessageTypeFlagsEXT,
                                                 const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
	if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0) {
		if (g_validation_errors++ == 0 && data != nullptr && data->pMessage != nullptr) g_first_validation_error = data->pMessage;
	}
	return VK_FALSE;
}

void Require(bool condition, const std::string& message) {
	if (!condition) throw std::runtime_error(message);
}

template <typename T>
T Checked(vk::ResultValue<T> result, const char* what) {
	Require(result.result == vk::Result::eSuccess, std::string(what) + " failed: " + vk::to_string(result.result));
	return result.value;
}

void Checked(vk::Result result, const char* what) {
	Require(result == vk::Result::eSuccess, std::string(what) + " failed: " + vk::to_string(result));
}

int NoDevice(const char* why) {
	const char* required = std::getenv("ANYPS5_REQUIRE_VULKAN");
	Require(required == nullptr || std::strcmp(required, "1") != 0, std::string("ANYPS5_REQUIRE_VULKAN=1 and ") + why);
	std::printf("%s_draw: skipped, %s\n", Name, why);
	return 77;
}

struct Coverage {
	uint32_t full    = 0;
	uint32_t half    = 0;
	uint32_t empty   = 0;
	uint32_t other   = 0;
};

int DrawMultisampleFragment() {
	const vk::detail::DynamicLoader loader;
	if (!loader.success()) return NoDevice("the Vulkan loader is missing");
	auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
	dispatch.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));

	const auto layers = vk::enumerateInstanceLayerProperties();
	const bool validation =
	    layers.result == vk::Result::eSuccess && std::ranges::any_of(layers.value, [](const vk::LayerProperties& layer) {
		    return std::string_view(layer.layerName.data()) == "VK_LAYER_KHRONOS_validation";
	    });
	const char* validation_layer = "VK_LAYER_KHRONOS_validation";
	const char* debug_extension  = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
	vk::ApplicationInfo application;
	application.apiVersion = VK_API_VERSION_1_3;
	vk::InstanceCreateInfo instance_info;
	instance_info.pApplicationInfo = &application;
	if (validation) {
		instance_info.enabledLayerCount       = 1;
		instance_info.ppEnabledLayerNames     = &validation_layer;
		instance_info.enabledExtensionCount   = 1;
		instance_info.ppEnabledExtensionNames = &debug_extension;
	}
	const auto created = vk::createInstance(instance_info);
	if (created.result != vk::Result::eSuccess) return NoDevice("no Vulkan 1.3 instance");
	const auto instance = created.value;
	dispatch.init(instance);
	vk::DebugUtilsMessengerEXT messenger;
	if (validation) {
		vk::DebugUtilsMessengerCreateInfoEXT messenger_info;
		messenger_info.messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eError;
		messenger_info.messageType     = vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation |
		                             vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral;
		messenger_info.pfnUserCallback = reinterpret_cast<vk::PFN_DebugUtilsMessengerCallbackEXT>(ValidationMessage);
		messenger = Checked(instance.createDebugUtilsMessengerEXT(messenger_info), "debug messenger");
	}

	vk::PhysicalDevice           physical;
	vk::PhysicalDeviceProperties physical_props {};
	uint32_t                     family = 0;
	for (const auto candidate: Checked(instance.enumeratePhysicalDevices(), "device enumeration")) {
		const auto extensions = Checked(candidate.enumerateDeviceExtensionProperties(nullptr), "device extensions");
		const auto has_ext    = [&](const char* ext) {
			return std::ranges::any_of(extensions, [ext](const auto& props) {
				return std::string_view(props.extensionName.data()) == ext;
			});
		};
		if (!has_ext(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) || !has_ext(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) ||
		    !has_ext(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME) || !has_ext(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME)) {
			continue;
		}
		vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_features;
		vk::PhysicalDeviceDepthClipControlFeaturesEXT        depth_clip_control;
		vk::PhysicalDeviceDepthClipEnableFeaturesEXT         depth_clip_enable;
		vk::PhysicalDeviceVulkan12Features                   v12_features;
		vk::PhysicalDeviceVulkan13Features                   v13_features;
		vk::PhysicalDeviceFeatures2                          features;
		v13_features.pNext       = &v12_features;
		v12_features.pNext       = &gpl_features;
		gpl_features.pNext       = &depth_clip_control;
		depth_clip_control.pNext = &depth_clip_enable;
		features.pNext           = &v13_features;
		candidate.getFeatures2(&features);
		const auto properties = candidate.getProperties();
		const auto families   = candidate.getQueueFamilyProperties();
		const auto graphics   = std::ranges::find_if(families, [](const auto& queue) {
			return static_cast<bool>(queue.queueFlags & vk::QueueFlagBits::eGraphics);
		});
		if (!gpl_features.graphicsPipelineLibrary || !depth_clip_control.depthClipControl ||
		    !depth_clip_enable.depthClipEnable || !v12_features.bufferDeviceAddress ||
		    !v12_features.uniformBufferStandardLayout || !v13_features.dynamicRendering ||
		    !features.features.sampleRateShading || !features.features.depthClamp || !features.features.depthBounds ||
		    !properties.limits.standardSampleLocations ||
		    !(properties.limits.framebufferColorSampleCounts & vk::SampleCountFlagBits::e4) || graphics == families.end()) {
			continue;
		}
		const bool software = properties.deviceType == vk::PhysicalDeviceType::eCpu;
		if (physical && software) continue;
		physical       = candidate;
		physical_props = properties;
		family         = static_cast<uint32_t>(graphics - families.begin());
		if (!software) break;
	}
	if (!physical) {
		if (messenger) instance.destroyDebugUtilsMessengerEXT(messenger);
		instance.destroy();
		return NoDevice("no Vulkan 1.3 device with graphics pipeline libraries, 4x color targets and sample shading");
	}

	const std::array<const char*, 4> enabled_extensions {
	    VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME,
	    VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME};
	const float               priority = 1.0f;
	vk::DeviceQueueCreateInfo queue_info;
	queue_info.queueFamilyIndex = family;
	queue_info.queueCount       = 1;
	queue_info.pQueuePriorities = &priority;
	vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_features;
	gpl_features.graphicsPipelineLibrary = VK_TRUE;
	vk::PhysicalDeviceDepthClipControlFeaturesEXT depth_clip_control;
	depth_clip_control.depthClipControl = VK_TRUE;
	vk::PhysicalDeviceDepthClipEnableFeaturesEXT depth_clip_enable;
	depth_clip_enable.depthClipEnable = VK_TRUE;
	vk::PhysicalDeviceVulkan12Features v12_features;
	v12_features.bufferDeviceAddress         = VK_TRUE;
	v12_features.uniformBufferStandardLayout = VK_TRUE;
	vk::PhysicalDeviceVulkan13Features v13_features;
	v13_features.dynamicRendering = VK_TRUE;
	v13_features.pNext            = &v12_features;
	v12_features.pNext            = &gpl_features;
	gpl_features.pNext            = &depth_clip_control;
	depth_clip_control.pNext      = &depth_clip_enable;
	vk::PhysicalDeviceFeatures2 features;
	features.features.sampleRateShading = VK_TRUE;
	features.features.depthClamp        = VK_TRUE;
	features.features.depthBounds       = VK_TRUE;
	features.pNext                      = &v13_features;
	vk::DeviceCreateInfo device_info;
	device_info.pNext                   = &features;
	device_info.queueCreateInfoCount    = 1;
	device_info.pQueueCreateInfos       = &queue_info;
	device_info.enabledExtensionCount   = static_cast<uint32_t>(enabled_extensions.size());
	device_info.ppEnabledExtensionNames = enabled_extensions.data();
	const auto device                   = Checked(physical.createDevice(device_info), "device creation");
	dispatch.init(device);
	const auto queue = device.getQueue(family, 0);

	GraphicContext graphics;
	graphics.instance                   = instance;
	graphics.physical_device            = physical;
	graphics.physical_device_properties = physical_props;
	graphics.device                     = device;
	graphics.queue_family               = family;
	graphics.queue                      = queue;
	graphics.pipeline_library_enabled   = true;
	graphics.image_heap_layout =
	    Checked(device.createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo {}), "image heap set layout");

	const auto make_module = [&](std::span<const uint32_t> spirv, ShaderType stage, uint64_t hash) {
		ShaderModule module {};
		module.info.stage       = stage;
		module.info.shader_hash = hash;
		vk::ShaderModuleCreateInfo info;
		info.codeSize = spirv.size() * sizeof(uint32_t);
		info.pCode    = spirv.data();
		module.module = Checked(device.createShaderModule(info), "shader module");
		return module;
	};
	const auto vertex = make_module(TriangleVertexSpirv, ShaderType::Vertex, 0x7472690000000601ull);
	const auto pixel  = make_module(WhitePixelSpirv, ShaderType::Pixel, 0x7768697400000602ull);

	constexpr uint32_t Side    = 4u;
	constexpr uint32_t Pixels  = Side * Side;
	constexpr uint32_t Bytes   = Pixels * 4u;
	constexpr auto     Format  = vk::Format::eR8G8B8A8Unorm;
	constexpr uint32_t Samples = 4u;

	GraphicsPipelineKey key {};
	key.stage_ids                              = {601u, 0u, 0u, 602u};
	key.rendering.color_count                  = 1u;
	key.rendering.color_formats[0]             = Format;
	key.rendering.depth_format                 = vk::Format::eUndefined;
	key.rendering.stencil_format               = vk::Format::eUndefined;
	key.static_params.topology                 = vk::PrimitiveTopology::eTriangleList;
	key.static_params.samples                  = Samples;
	key.static_params.polygon_mode             = vk::PolygonMode::eFill;
	key.static_params.depth_clip_enable        = true;
	key.static_params.color_mask[0]            = 0x0fu;
	key.static_params.color_srcblend[0]        = static_cast<uint32_t>(Prospero::BlendFactor::kOne);
	key.static_params.color_destblend[0]       = static_cast<uint32_t>(Prospero::BlendFactor::kZero);
	key.static_params.color_comb_fcn[0]        = static_cast<uint32_t>(Prospero::BlendOp::kAdd);
	auto shaded_key                            = key;
	shaded_key.static_params.sample_shading_enable = true;
	const PipelineLibraries::Stages stages {&vertex, nullptr, nullptr, &pixel};

	g_spy.real                         = dispatch.vkCreateGraphicsPipelines;
	dispatch.vkCreateGraphicsPipelines = SpyCreateGraphicsPipelines;
	Common::InitializeThreads();
	Config::Initialize();
	graphics.pipeline_library_enabled = false;
	auto cache                        = std::make_unique<PipelineCache>(graphics, nullptr);
	graphics.pipeline_library_enabled = true;
	auto libraries                    = std::make_unique<PipelineLibraries>(*cache);

	PipelineCache::Pipeline plain {};
	plain.native_bindings = true;
	CreateGraphicsPipelineLayout(graphics, plain, key, stages);
	Require(PipelineLibraries::Eligible(stages) && libraries->Link(plain, key, stages),
	        "PipelineLibraries::Link failed for a 4x pipeline without sample shading");
	std::vector<FragmentLibrary> plain_fragments;
	{
		std::lock_guard lock(g_spy.mutex);
		plain_fragments = std::exchange(g_spy.fragments, {});
	}
	Require(plain_fragments.size() == 1u && !plain_fragments[0].multisample_state,
	        "the fragment library of a pixel shader that does not shade each sample must have no multisample state");

	PipelineCache::Pipeline shaded {};
	shaded.native_bindings = true;
	CreateGraphicsPipelineLayout(graphics, shaded, shaded_key, stages);
	Require(libraries->Link(shaded, shaded_key, stages), "PipelineLibraries::Link failed for a 4x sample-shaded pipeline");
	std::vector<FragmentLibrary> shaded_fragments;
	{
		std::lock_guard lock(g_spy.mutex);
		shaded_fragments = std::exchange(g_spy.fragments, {});
	}
	Require(shaded_fragments.size() == 1u && shaded_fragments[0].multisample_state &&
	            shaded_fragments[0].samples == VK_SAMPLE_COUNT_4_BIT && shaded_fragments[0].sample_shading,
	        "the fragment library of a sample-shaded draw must carry the 4x multisample state with sample shading");

	const auto memory_types = physical.getMemoryProperties();
	const auto allocate     = [&](const vk::MemoryRequirements& needs, vk::MemoryPropertyFlags flags) {
		for (uint32_t type = 0; type < memory_types.memoryTypeCount; type++) {
			if (((needs.memoryTypeBits >> type) & 1u) == 0u || (memory_types.memoryTypes[type].propertyFlags & flags) != flags) {
				continue;
			}
			vk::MemoryAllocateInfo info;
			info.allocationSize  = needs.size;
			info.memoryTypeIndex = type;
			return Checked(device.allocateMemory(info), "memory allocation");
		}
		Require(false, "no suitable memory type");
		return vk::DeviceMemory {};
	};
	const auto make_image = [&](vk::SampleCountFlagBits samples, vk::ImageUsageFlags usage, vk::Image& image,
	                            vk::DeviceMemory& memory, vk::ImageView& view) {
		vk::ImageCreateInfo info;
		info.imageType   = vk::ImageType::e2D;
		info.format      = Format;
		info.extent      = vk::Extent3D {Side, Side, 1u};
		info.mipLevels   = 1u;
		info.arrayLayers = 1u;
		info.samples     = samples;
		info.tiling      = vk::ImageTiling::eOptimal;
		info.usage       = usage;
		image            = Checked(device.createImage(info), "image creation");
		memory           = allocate(device.getImageMemoryRequirements(image), vk::MemoryPropertyFlagBits::eDeviceLocal);
		Checked(device.bindImageMemory(image, memory, 0), "image bind");
		vk::ImageViewCreateInfo view_info;
		view_info.image            = image;
		view_info.viewType         = vk::ImageViewType::e2D;
		view_info.format           = Format;
		view_info.subresourceRange = vk::ImageSubresourceRange {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
		view                       = Checked(device.createImageView(view_info), "image view creation");
	};
	vk::Image        multisampled, resolved;
	vk::DeviceMemory multisampled_memory, resolved_memory;
	vk::ImageView    multisampled_view, resolved_view;
	make_image(vk::SampleCountFlagBits::e4, vk::ImageUsageFlagBits::eColorAttachment, multisampled, multisampled_memory,
	           multisampled_view);
	make_image(vk::SampleCountFlagBits::e1, vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc,
	           resolved, resolved_memory, resolved_view);

	vk::BufferCreateInfo readback_info;
	readback_info.size  = Bytes;
	readback_info.usage = vk::BufferUsageFlagBits::eTransferDst;
	const auto readback        = Checked(device.createBuffer(readback_info), "readback buffer");
	const auto readback_memory = allocate(device.getBufferMemoryRequirements(readback),
	                                      vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
	Checked(device.bindBufferMemory(readback, readback_memory, 0), "readback buffer bind");

	vk::CommandPoolCreateInfo pool_info;
	pool_info.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
	pool_info.queueFamilyIndex = family;
	const auto pool            = Checked(device.createCommandPool(pool_info), "command pool");
	vk::CommandBufferAllocateInfo command_info;
	command_info.commandPool        = pool;
	command_info.commandBufferCount = 1;
	const auto command = Checked(device.allocateCommandBuffers(command_info), "command buffer").front();
	const auto fence   = Checked(device.createFence(vk::FenceCreateInfo {}), "fence");

	const auto barrier = [&](vk::Image image, vk::ImageLayout from, vk::ImageLayout to, vk::AccessFlags source,
	                         vk::AccessFlags target, vk::PipelineStageFlags before, vk::PipelineStageFlags after) {
		vk::ImageMemoryBarrier info;
		info.srcAccessMask       = source;
		info.dstAccessMask       = target;
		info.oldLayout           = from;
		info.newLayout           = to;
		info.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		info.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		info.image               = image;
		info.subresourceRange    = vk::ImageSubresourceRange {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
		command.pipelineBarrier(before, after, {}, 0, nullptr, 0, nullptr, 1, &info);
	};

	const auto draw = [&](const PipelineCache::Pipeline& pipeline) {
		Checked(command.reset(), "command reset");
		Checked(command.begin(vk::CommandBufferBeginInfo {}), "command begin");
		for (const auto image: {multisampled, resolved}) {
			barrier(image, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal, {},
			        vk::AccessFlagBits::eColorAttachmentWrite, vk::PipelineStageFlagBits::eTopOfPipe,
			        vk::PipelineStageFlagBits::eColorAttachmentOutput);
		}
		vk::RenderingAttachmentInfo target;
		target.imageView          = multisampled_view;
		target.imageLayout        = vk::ImageLayout::eColorAttachmentOptimal;
		target.resolveMode        = vk::ResolveModeFlagBits::eAverage;
		target.resolveImageView   = resolved_view;
		target.resolveImageLayout = vk::ImageLayout::eColorAttachmentOptimal;
		target.loadOp             = vk::AttachmentLoadOp::eClear;
		target.storeOp            = vk::AttachmentStoreOp::eDontCare;
		const vk::Rect2D scissor {{0, 0}, {Side, Side}};
		vk::RenderingInfo pass;
		pass.renderArea           = scissor;
		pass.layerCount           = 1u;
		pass.colorAttachmentCount = 1u;
		pass.pColorAttachments    = &target;
		command.beginRendering(&pass);
		command.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline.pipeline);
		const vk::Viewport viewport {0.0f, 0.0f, static_cast<float>(Side), static_cast<float>(Side), 0.0f, 1.0f};
		command.setViewportWithCount(1u, &viewport);
		command.setScissorWithCount(1u, &scissor);
		command.setLineWidth(1.0f);
		command.setCullMode(vk::CullModeFlagBits::eNone);
		command.setFrontFace(vk::FrontFace::eCounterClockwise);
		command.setDepthTestEnable(VK_FALSE);
		command.setDepthWriteEnable(VK_FALSE);
		command.setDepthCompareOp(vk::CompareOp::eAlways);
		command.setDepthBiasEnable(VK_FALSE);
		command.setDepthBias(0.0f, 0.0f, 0.0f);
		command.setStencilTestEnable(VK_FALSE);
		command.setStencilOp(vk::StencilFaceFlagBits::eFrontAndBack, vk::StencilOp::eKeep, vk::StencilOp::eKeep,
		                     vk::StencilOp::eKeep, vk::CompareOp::eAlways);
		command.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack, 0xffu);
		command.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, 0u);
		command.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack, 0xffu);
		const float blend_constants[4] {0.0f, 0.0f, 0.0f, 0.0f};
		command.setBlendConstants(blend_constants);
#if !defined(__APPLE__)
		command.setDepthBoundsTestEnable(VK_FALSE);
		command.setDepthBounds(0.0f, 1.0f);
#endif
		command.draw(3u, 1u, 0u, 0u);
		command.endRendering();
		barrier(resolved, vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::eTransferSrcOptimal,
		        vk::AccessFlagBits::eColorAttachmentWrite, vk::AccessFlagBits::eTransferRead,
		        vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eTransfer);
		vk::BufferImageCopy copy;
		copy.imageSubresource = vk::ImageSubresourceLayers {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u};
		copy.imageExtent      = vk::Extent3D {Side, Side, 1u};
		command.copyImageToBuffer(resolved, vk::ImageLayout::eTransferSrcOptimal, readback, 1, &copy);
		vk::BufferMemoryBarrier host;
		host.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
		host.dstAccessMask       = vk::AccessFlagBits::eHostRead;
		host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		host.buffer              = readback;
		host.size                = Bytes;
		command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, 0, nullptr, 1,
		                        &host, 0, nullptr);
		Checked(command.end(), "command end");
		vk::SubmitInfo submit;
		submit.commandBufferCount = 1;
		submit.pCommandBuffers    = &command;
		Checked(device.resetFences(1, &fence), "fence reset");
		Checked(queue.submit(1, &submit, fence), "queue submit");
		Checked(device.waitForFences(1, &fence, VK_TRUE, 5000000000ull), "waitForFences");
		const auto* bytes = static_cast<const uint8_t*>(Checked(device.mapMemory(readback_memory, 0, Bytes), "readback map"));
		Coverage coverage;
		for (uint32_t i = 0; i < Pixels; i++) {
			const auto* texel = bytes + i * 4u;
			const bool  gray  = texel[0] == texel[1] && texel[1] == texel[2] && texel[2] == texel[3];
			if (gray && texel[0] == 255u) {
				coverage.full++;
			} else if (gray && texel[0] == 0u) {
				coverage.empty++;
			} else if (gray && texel[0] >= 120u && texel[0] <= 135u) {
				coverage.half++;
			} else {
				coverage.other++;
			}
		}
		device.unmapMemory(readback_memory);
		return coverage;
	};

	const auto expected = [](const Coverage& coverage) {
		return coverage.full == 6u && coverage.half == 4u && coverage.empty == 6u && coverage.other == 0u;
	};
	const auto describe = [](const Coverage& coverage) {
		return std::to_string(coverage.full) + " covered, " + std::to_string(coverage.half) + " half covered, " +
		       std::to_string(coverage.empty) + " empty, " + std::to_string(coverage.other) + " other";
	};
	const auto plain_coverage = draw(plain);
	Require(expected(plain_coverage),
	        "the 4x draw through a fragment library without multisample state resolved to " + describe(plain_coverage) +
	            ", expected 6 covered, 4 half covered and 6 empty pixels");
	const auto shaded_coverage = draw(shaded);
	Require(expected(shaded_coverage), "the 4x sample-shaded draw resolved to " + describe(shaded_coverage) +
	                                       ", expected 6 covered, 4 half covered and 6 empty pixels");

	device.destroyFence(fence);
	device.destroyCommandPool(pool);
	device.destroyBuffer(readback);
	device.freeMemory(readback_memory);
	for (const auto& [image, memory, view]: {std::tuple {multisampled, multisampled_memory, multisampled_view},
	                                        std::tuple {resolved, resolved_memory, resolved_view}}) {
		device.destroyImageView(view);
		device.destroyImage(image);
		device.freeMemory(memory);
	}
	for (auto* pipeline: {&plain, &shaded}) {
		device.destroyPipeline(pipeline->pipeline);
		device.destroyPipelineLayout(pipeline->pipeline_layout);
		device.destroyDescriptorSetLayout(pipeline->descriptor_set_layout);
		device.destroyDescriptorSetLayout(pipeline->fragment_set_layout);
	}
	libraries.reset();
	cache.reset();
	Config::Shutdown();
	dispatch.vkCreateGraphicsPipelines = g_spy.real;
	device.destroyShaderModule(pixel.module);
	device.destroyShaderModule(vertex.module);
	device.destroyDescriptorSetLayout(graphics.image_heap_layout);
	device.destroy();
	if (messenger) instance.destroyDebugUtilsMessengerEXT(messenger);
	instance.destroy();
	Require(g_validation_errors == 0u, std::to_string(g_validation_errors) + " validation error(s), first: " +
	                                       g_first_validation_error);
	std::printf("%s_draw: ok, fragment library without multisample state and with sample shading, validation %s\n", Name,
	            validation ? "on" : "unavailable");
	return 0;
}

}

extern "C" int RunKytyGplMultisampleFragmentTest(int, char**) {
	try {
		return DrawMultisampleFragment();
	} catch (const std::exception& error) {
		std::fprintf(stderr, "%s_draw: FAILED: %s\n", Name, error.what());
		return 1;
	}
}
