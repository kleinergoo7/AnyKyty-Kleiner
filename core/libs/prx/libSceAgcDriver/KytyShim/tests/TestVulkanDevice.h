#ifndef KYTY_SHIM_TESTS_TEST_VULKAN_DEVICE_H_
#define KYTY_SHIM_TESTS_TEST_VULKAN_DEVICE_H_

#include "common/stringUtils.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace KytyShimTests {

inline std::vector<vk::PhysicalDevice> SelectPhysicalDevicesForFixture(std::vector<vk::PhysicalDevice> devices) {
	const char* requested = std::getenv("ANYPS5_GPU");
	const std::string filter = Common::ToLower(requested != nullptr ? requested : "");
	if (filter.empty()) return devices;
	std::vector<vk::PhysicalDevice> selected;
	std::string names;
	for (const auto device: devices) {
		const std::string name = device.getProperties().deviceName.data();
		names += names.empty() ? "" : ", ";
		names += name;
		if (Common::ToLower(name).find(filter) != std::string::npos) selected.push_back(device);
	}
	if (selected.empty()) {
		std::fprintf(stderr, "Kyty shim test: FAILED: ANYPS5_GPU=\"%s\" matches no Vulkan device; devices: %s\n",
		             requested, names.empty() ? "(none)" : names.c_str());
		std::exit(1);
	}
	return selected;
}

struct TestVulkanDevice {
	vk::detail::DynamicLoader loader;
	Libs::Graphics::GraphicContext graphics;

	const char* Initialize(bool require_tiling = false, bool sparse_buffers = false,
	                       bool discrete_budget = false, bool nonuniform_storage_buffers = false) {
		if (!loader.success()) {
			return "Vulkan loader unavailable";
		}
		const auto get_instance = loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
		if (get_instance == nullptr) {
			return "Vulkan loader unavailable";
		}
		VULKAN_HPP_DEFAULT_DISPATCHER.init(get_instance);
		const vk::ApplicationInfo app {.pApplicationName = "Kyty shim test",
		                               .apiVersion = Libs::Graphics::VULKAN_TARGET_API_VERSION};
		const vk::InstanceCreateInfo instance_info {.pApplicationInfo = &app};
		if (vk::createInstance(&instance_info, nullptr, &graphics.instance) != vk::Result::eSuccess) {
			return "could not create a Vulkan 1.3 instance";
		}
		VULKAN_HPP_DEFAULT_DISPATCHER.init(graphics.instance);
		const auto devices = graphics.instance.enumeratePhysicalDevices();
		if (devices.result != vk::Result::eSuccess) {
			return "Vulkan device enumeration failed";
		}
		const char* requested = std::getenv("ANYPS5_GPU");
		for (const auto device : SelectPhysicalDevicesForFixture(devices.value)) {
			if (InitializeDevice(device, require_tiling, sparse_buffers, discrete_budget,
			                     nonuniform_storage_buffers)) {
				std::fprintf(stderr, "Kyty shim test: selected Vulkan device %s\n",
				             graphics.physical_device_properties.deviceName.data());
				return nullptr;
			}
		}
		return requested == nullptr || *requested == '\0' ? "no Vulkan device supports the fixture"
		                      : "matching Vulkan device does not support the fixture";
	}

	~TestVulkanDevice() {
		if (graphics.allocator != nullptr) {
			graphics.DestroyAllocator();
		}
		if (graphics.device != nullptr) {
			graphics.device.destroy();
		}
		if (graphics.instance != nullptr) {
			graphics.instance.destroy();
		}
	}

private:
	bool InitializeDevice(vk::PhysicalDevice physical, bool require_tiling, bool sparse_buffers,
	                      bool discrete_budget, bool nonuniform_storage_buffers) {
		vk::PhysicalDeviceVulkan12Properties limits {};
		vk::PhysicalDeviceVulkan11Properties properties11 {.pNext = &limits};
		vk::PhysicalDeviceProperties2 properties {.pNext = &properties11};
		physical.getProperties2(&properties);
		if (discrete_budget && properties.properties.deviceType != vk::PhysicalDeviceType::eDiscreteGpu) {
			return false;
		}
		if (properties.properties.apiVersion < Libs::Graphics::VULKAN_TARGET_API_VERSION ||
		    std::min({limits.maxDescriptorSetUpdateAfterBindSampledImages,
		              limits.maxPerStageDescriptorUpdateAfterBindSampledImages,
		              limits.maxPerStageUpdateAfterBindResources}) < Libs::Graphics::ShaderRecompiler::IR::ImageHeapCapacity) {
			return false;
		}
		const auto families = physical.getQueueFamilyProperties();
		const auto queue_flags = vk::QueueFlagBits::eGraphics | vk::QueueFlagBits::eCompute;
		const auto family = std::ranges::find_if(families, [queue_flags](const auto& properties) {
			return (properties.queueFlags & queue_flags) == queue_flags;
		});
		if (family == families.end()) {
			return false;
		}
		const auto extensions = physical.enumerateDeviceExtensionProperties(nullptr);
		const std::array required_extensions {
		    VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
		    VK_EXT_MEMORY_BUDGET_EXTENSION_NAME};
		const auto extension_count = discrete_budget ? required_extensions.size() : required_extensions.size() - 1;
		if (extensions.result != vk::Result::eSuccess ||
		    !std::ranges::all_of(std::span {required_extensions.data(), extension_count}, [&extensions](const char* extension) {
			    return std::ranges::any_of(extensions.value, [extension](const auto& properties) {
				    return std::string_view(properties.extensionName.data()) == extension;
			    });
		    })) {
			return false;
		}
		vk::PhysicalDeviceRobustness2FeaturesEXT supported_robustness {};
		vk::PhysicalDeviceVulkan12Features supported12 {.pNext = &supported_robustness};
		vk::PhysicalDeviceVulkan11Features supported11 {.pNext = &supported12};
		vk::PhysicalDeviceVulkan13Features supported13 {.pNext = &supported11};
		vk::PhysicalDeviceFeatures2 supported {.pNext = &supported13};
		physical.getFeatures2(&supported);
		if (!supported.features.shaderInt64 || !supported.features.sampleRateShading ||
		    !supported_robustness.nullDescriptor ||
		    (require_tiling && (!supported11.storageBuffer16BitAccess ||
		                        !supported12.storageBuffer8BitAccess)) ||
		    (nonuniform_storage_buffers && !supported12.shaderStorageBufferArrayNonUniformIndexing) ||
		    !supported12.descriptorBindingSampledImageUpdateAfterBind ||
		    !supported12.descriptorBindingUpdateUnusedWhilePending ||
		    !supported12.descriptorBindingPartiallyBound || !supported12.hostQueryReset ||
		    !supported12.timelineSemaphore || !supported12.bufferDeviceAddress ||
		    !supported13.synchronization2 || !supported13.dynamicRendering ||
		    !supported13.maintenance4) {
			return false;
		}
		vk::PhysicalDeviceRobustness2FeaturesEXT robustness {.nullDescriptor = VK_TRUE};
		vk::PhysicalDeviceVulkan12Features features12 {
		    .pNext = &robustness,
		    .storageBuffer8BitAccess = require_tiling,
		    .shaderStorageBufferArrayNonUniformIndexing = nonuniform_storage_buffers,
		    .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE,
		    .descriptorBindingUpdateUnusedWhilePending = VK_TRUE,
		    .descriptorBindingPartiallyBound = VK_TRUE,
		    .hostQueryReset = VK_TRUE,
		    .timelineSemaphore = VK_TRUE,
		    .bufferDeviceAddress = VK_TRUE};
		vk::PhysicalDeviceVulkan11Features features11 {
		    .pNext = &features12, .storageBuffer16BitAccess = require_tiling};
		const vk::PhysicalDeviceVulkan13Features features13 {
		    .pNext = &features11, .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE,
		    .maintenance4 = VK_TRUE};
		const bool sparse = sparse_buffers && supported.features.sparseBinding &&
		                    supported.features.sparseResidencyBuffer &&
		                    properties.properties.sparseProperties.residencyNonResidentStrict &&
		                    static_cast<bool>(family->queueFlags & vk::QueueFlagBits::eSparseBinding);
		const vk::PhysicalDeviceFeatures core_features {
		    .sampleRateShading = VK_TRUE,
		    .shaderStorageImageMultisample = supported.features.shaderStorageImageMultisample,
		    .shaderInt64 = VK_TRUE,
		    .sparseBinding = sparse ? VK_TRUE : VK_FALSE,
		    .sparseResidencyBuffer = sparse ? VK_TRUE : VK_FALSE};
		const float priority = 1.0f;
		const vk::DeviceQueueCreateInfo queue_info {
		    .queueFamilyIndex = static_cast<uint32_t>(family - families.begin()),
		    .queueCount = 1, .pQueuePriorities = &priority};
		const vk::DeviceCreateInfo device_info {
		    .pNext = &features13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
		    .enabledExtensionCount = static_cast<uint32_t>(extension_count),
		    .ppEnabledExtensionNames = required_extensions.data(),
		    .pEnabledFeatures = &core_features};
		if (physical.createDevice(&device_info, nullptr, &graphics.device) != vk::Result::eSuccess) {
			return false;
		}
		VULKAN_HPP_DEFAULT_DISPATCHER.init(graphics.device);
		graphics.physical_device = physical;
		graphics.physical_device_properties = properties.properties;
		graphics.subgroup_supported_stages = properties11.subgroupSupportedStages;
		graphics.subgroup_supported_operations = properties11.subgroupSupportedOperations;
		if (!core_features.shaderStorageImageMultisample) {
			graphics.physical_device_properties.limits.storageImageSampleCounts = vk::SampleCountFlagBits::e1;
		}
		graphics.physical_device_memory_properties = physical.getMemoryProperties();
		graphics.memory_budget_ext_enabled = discrete_budget;
		graphics.queue_family = queue_info.queueFamilyIndex;
		graphics.device.getQueue(graphics.queue_family, 0, &graphics.queue);
		graphics.occlusion_queries_enabled = true;
		graphics.partial_buffers_enabled = sparse;
		return true;
	}
};

}

#endif
