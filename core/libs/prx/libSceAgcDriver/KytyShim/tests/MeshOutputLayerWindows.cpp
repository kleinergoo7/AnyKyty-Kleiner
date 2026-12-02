#include "common/emulatorConfig.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineLibrary.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"
#include "graphics/shader/shader.h"
#include "prx/libkernel/include/Api.hpp"

#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/spirv.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;

constexpr const char* Name = "kyty_shim_mesh_output_layer_windows";

constexpr std::array<uint32_t, 22> MeshInstanceLayerProgram {
    0xbefc03ffu, 0x00001003u, 0xbf900009u, 0x7e0202f3u, 0x7e0402f3u, 0x7e060280u, 0x7e0802f2u,
    0x7e0c02ffu, 0x40400000u, 0x7d840a81u, 0x02020d01u, 0x7d840a82u, 0x02040d02u, 0x7e0e02ffu,
    0x00200400u, 0xf80000cfu, 0x04030201u, 0xf80000d4u, 0x00080000u, 0xf8000941u, 0x00000007u,
    0xbf810000u,
};

constexpr std::array<uint32_t, 20> MeshWithoutLayerProgram {
    0xbefc03ffu, 0x00001003u, 0xbf900009u, 0x7e0202f3u, 0x7e0402f3u, 0x7e060280u, 0x7e0802f2u,
    0x7e0c02ffu, 0x40400000u, 0x7d840a81u, 0x02020d01u, 0x7d840a82u, 0x02040d02u, 0x7e0e02ffu,
    0x00200400u, 0xf80000cfu, 0x04030201u, 0xf8000941u, 0x00000007u, 0xbf810000u,
};

constexpr std::array<uint32_t, 20> PixelLayerColorProgram {
    0xd5480001u, 0x022d2100u, 0x4a040281u, 0x7e040d02u, 0x100404ffu, 0x3b808081u, 0x36060287u,
    0x4a060681u, 0x7e060d03u, 0x100606ffu, 0x3c808081u, 0x2c080283u, 0x4a080881u, 0x7e080d04u,
    0x100808ffu, 0x3d808081u, 0x7e0a02f2u, 0xf800180fu, 0x05040302u, 0xbf810000u,
};

void Require(bool condition, const std::string& message) {
	if (condition) return;
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, message.c_str());
	std::exit(1);
}

template <class T>
T Checked(vk::ResultValue<T> result, const char* what) {
	Require(result.result == vk::Result::eSuccess,
	        std::string(what) + " failed: " + vk::to_string(result.result));
	return std::move(result.value);
}

void Checked(vk::Result result, const char* what) {
	Require(result == vk::Result::eSuccess, std::string(what) + " failed: " + vk::to_string(result));
}

int NoDevice(const char* why) {
	const char* required = std::getenv("ANYPS5_REQUIRE_VULKAN");
	Require(required == nullptr || std::strcmp(required, "1") != 0,
	        std::string("ANYPS5_REQUIRE_VULKAN=1 and ") + why);
	std::printf("%s_draw: skipped, %s\n", Name, why);
	return 77;
}

void ValidateSpirv(std::span<const uint32_t> spirv) {
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer(
	    [&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
		    messages += message;
		    messages += '\n';
	    });
	spvtools::ValidatorOptions validator;
	validator.SetUniformBufferStandardLayout(true);
	validator.SetScalarBlockLayout(true);
	Require(tools.Validate(spirv.data(), spirv.size(), validator),
	        std::string("SPIR-V validation failed:\n") + messages);
}

std::vector<uint32_t> CompileMesh(bool with_layer, uint32_t host_subgroup_size, bool pad_lds) {
	std::vector<uint32_t> code;
	if (with_layer) {
		code.assign(MeshInstanceLayerProgram.begin(), MeshInstanceLayerProgram.end());
	} else {
		code.assign(MeshWithoutLayerProgram.begin(), MeshWithoutLayerProgram.end());
	}

	ShaderVertexInputInfo vertex {};
	vertex.logical_stage              = ShaderType::Mesh;
	vertex.wave_size                  = 64u;
	vertex.pa_cl_vs_out_cntl          = with_layer ? ((1u << 21u) | (1u << 18u)) : 0u;
	vertex.mesh.lds_size_dwords       = 128u;
	vertex.mesh.threads_num[0]        = 64u;
	vertex.mesh.threads_num[1]        = 1u;
	vertex.mesh.threads_num[2]        = 1u;
	vertex.mesh.host_subgroup_size    = host_subgroup_size;
	vertex.mesh.vertices_per_group    = 3u;
	vertex.mesh.primitives_per_group  = 1u;
	vertex.mesh.max_vertices          = 64u;
	vertex.mesh.max_primitives        = 1u;
	vertex.mesh.input_primitive       = static_cast<uint32_t>(Prospero::PrimitiveType::kTriList);
	vertex.mesh.output_primitive_size = 3u;
	vertex.mesh.provoking_vertex      = 0u;
	vertex.mesh.fast_launch           = false;

	std::array<uint32_t, 2>    user_data {};
	Recompiler::Spirv::Profile profile {.mesh_lds_padding = pad_lds};
	Recompiler::CompileOptions options {};
	options.stage             = ShaderType::Mesh;
	options.wave_size         = 64u;
	options.user_data_base    = 8u;
	options.user_data         = user_data;
	options.shader_hash       = with_layer ? 0x6c61796572000001ull : 0x6c61796572000002ull;
	options.profile           = &profile;
	options.input_info.vertex = &vertex;

	const auto                       source     = Recompiler::PrepareShaderSource(code, options);
	auto                             translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto                       plan       = Recompiler::IR::ExtractResourcePlan(translated.program);
	const Recompiler::IR::SrtRuntime runtime {};
	Recompiler::IR::ResourceSnapshot       snapshot;
	Recompiler::IR::ResourceSpecialization specialization;
	Require(Recompiler::IR::MaterializeResources(plan, runtime, snapshot, specialization),
	        "failed to materialize mesh resources");
	auto compiled = Recompiler::CompileProgram(std::move(translated), options, specialization,
	                                           Recompiler::IR::PushData::MeshDrawDwordCount);
	ValidateSpirv(compiled.spirv);
	return compiled.spirv;
}

std::vector<uint32_t> CompilePixelLayer() {
	std::vector<uint32_t> code(PixelLayerColorProgram.begin(), PixelLayerColorProgram.end());

	ShaderPixelInputInfo pixel {};
	pixel.wave_size              = 64u;
	pixel.ps_ancillary           = true;
	pixel.target_shader_mask     = 0xfu;
	pixel.target_output_mode[0]  = 9u;
	pixel.target_export_mapping.fill(Prospero::ColorComponentMapping {});

	Recompiler::Spirv::Profile profile {};
	Recompiler::CompileOptions options {};
	options.stage            = ShaderType::Pixel;
	options.wave_size        = 64u;
	options.shader_hash      = 0x6c61796572000003ull;
	options.profile          = &profile;
	options.input_info.pixel = &pixel;

	const auto                       source     = Recompiler::PrepareShaderSource(code, options);
	auto                             translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto                       plan       = Recompiler::IR::ExtractResourcePlan(translated.program);
	const Recompiler::IR::SrtRuntime runtime {};
	Recompiler::IR::ResourceSnapshot       snapshot;
	Recompiler::IR::ResourceSpecialization specialization;
	Require(Recompiler::IR::MaterializeResources(plan, runtime, snapshot, specialization),
	        "failed to materialize pixel resources");
	auto compiled = Recompiler::CompileProgram(std::move(translated), options, specialization,
	                                           Recompiler::IR::PushData::PixelStart);
	ValidateSpirv(compiled.spirv);
	return compiled.spirv;
}

struct SpecInspection {
	std::map<uint32_t, uint32_t> spec_id_to_result;
	std::map<uint32_t, uint32_t> result_to_default;
	std::map<uint32_t, uint32_t> result_spec_count;
	bool                         has_layer_add_with_spec = false;
};

SpecInspection InspectSpecs(std::span<const uint32_t> words) {
	SpecInspection out;
	std::set<uint32_t> layer_vars;
	std::set<uint32_t> layer_values;
	std::map<uint32_t, uint32_t> result_to_spec_id;
	for (size_t at = 5; at < words.size();) {
		const uint32_t count = words[at] >> spv::WordCountShift;
		if (count == 0 || at + count > words.size()) break;
		const auto op = static_cast<spv::Op>(words[at] & spv::OpCodeMask);
		if (op == spv::OpDecorate && count >= 4u) {
			const auto target = words[at + 1u];
			const auto deco   = static_cast<spv::Decoration>(words[at + 2u]);
			if (deco == spv::DecorationSpecId) {
				out.spec_id_to_result[words[at + 3u]] = target;
				result_to_spec_id[target]             = words[at + 3u];
				out.result_spec_count[target]++;
			} else if (deco == spv::DecorationBuiltIn &&
			           static_cast<spv::BuiltIn>(words[at + 3u]) == spv::BuiltInLayer) {
				layer_vars.insert(target);
			}
		} else if (op == spv::OpSpecConstant && count == 4u) {
			out.result_to_default[words[at + 2u]] = words[at + 3u];
		} else if (op == spv::OpLoad && count >= 4u && layer_vars.contains(words[at + 3u])) {
			layer_values.insert(words[at + 2u]);
		} else if (op == spv::OpBitcast && count >= 4u && layer_values.contains(words[at + 3u])) {
			layer_values.insert(words[at + 2u]);
		} else if (op == spv::OpIAdd && count >= 5u) {
			const auto a = words[at + 3u];
			const auto b = words[at + 4u];
			const auto base_it = out.spec_id_to_result.find(Recompiler::Spirv::MeshLayerBaseSpecId);
			if (base_it != out.spec_id_to_result.end()) {
				const auto base_id = base_it->second;
				if ((layer_values.contains(a) && b == base_id) ||
				    (layer_values.contains(b) && a == base_id)) {
					out.has_layer_add_with_spec = true;
				}
			}
		}
		at += count;
	}
	return out;
}

void VerifyCodegenAndManifest() {
	for (const uint32_t subgroup: {32u, 64u}) {
		for (const bool pad: {false, true}) {
			const auto mesh_spirv = CompileMesh(true, subgroup, pad);
			const auto info       = InspectSpecs(mesh_spirv);
			const auto base_it    = info.spec_id_to_result.find(Recompiler::Spirv::MeshLayerBaseSpecId);
			const auto count_it   = info.spec_id_to_result.find(Recompiler::Spirv::MeshLayerCountSpecId);
			Require(base_it != info.spec_id_to_result.end(), "mesh SPIR-V missing MeshLayerBaseSpecId");
			Require(count_it != info.spec_id_to_result.end(), "mesh SPIR-V missing MeshLayerCountSpecId");
			Require(base_it->second != count_it->second, "layer base and count shared a SPIR-V ID");
			Require(info.result_to_default.at(base_it->second) == 0u, "layer base default must be 0");
			Require(info.result_to_default.at(count_it->second) == 0u, "layer count default must be 0");
			Require(info.result_spec_count.at(base_it->second) == 1u, "duplicate SpecId decoration on base");
			Require(info.result_spec_count.at(count_it->second) == 1u, "duplicate SpecId decoration on count");
			if (pad) {
				const auto alloc_it =
				    info.spec_id_to_result.find(Recompiler::Spirv::MeshAllocationLengthSpecId);
				Require(alloc_it != info.spec_id_to_result.end(), "missing MeshAllocationLengthSpecId");
				Require(alloc_it->second != base_it->second && alloc_it->second != count_it->second,
				        "layer spec constants collided with MeshAllocationLengthSpecId");
			}

			const auto plain_spirv = CompileMesh(false, subgroup, pad);
			const auto plain_info  = InspectSpecs(plain_spirv);
			Require(!plain_info.spec_id_to_result.contains(Recompiler::Spirv::MeshLayerBaseSpecId),
			        "mesh without Layer output emitted MeshLayerBaseSpecId");
			Require(!plain_info.spec_id_to_result.contains(Recompiler::Spirv::MeshLayerCountSpecId),
			        "mesh without Layer output emitted MeshLayerCountSpecId");
		}
	}

	const auto pixel_spirv = CompilePixelLayer();
	const auto pixel_info  = InspectSpecs(pixel_spirv);
	const auto base_it     = pixel_info.spec_id_to_result.find(Recompiler::Spirv::MeshLayerBaseSpecId);
	Require(base_it != pixel_info.spec_id_to_result.end(), "pixel SPIR-V missing MeshLayerBaseSpecId");
	Require(pixel_info.result_to_default.at(base_it->second) == 0u, "pixel layer base default must be 0");
	Require(pixel_info.result_spec_count.at(base_it->second) == 1u,
	        "duplicate SpecId decoration on pixel layer base");
	Require(pixel_info.has_layer_add_with_spec,
	        "pixel SPIR-V did not add MeshLayerBaseSpecId to BuiltIn Layer");

	PipelineManifest manifest;
	ManifestModule   mesh_mod {.stage = ShaderType::Mesh, .code_hash = 0x1111222233334444ull};
	mesh_mod.input.emplace<ShaderVertexInputInfo>().logical_stage = ShaderType::Mesh;
	ManifestModule pixel_mod {.stage = ShaderType::Pixel, .code_hash = 0x5555666677778888ull};
	pixel_mod.input.emplace<ShaderPixelInputInfo>();
	manifest.modules = {mesh_mod, pixel_mod};
	ManifestPipeline pipeline;
	pipeline.stages                         = {0, ManifestPipeline::NoStage, ManifestPipeline::NoStage, 1};
	pipeline.key.static_params.mesh_layer_base  = 16u;
	pipeline.key.static_params.mesh_layer_count = 8u;
	manifest.pipelines                      = {pipeline};
	const auto saved                        = SaveManifest(manifest);
	const std::string text(reinterpret_cast<const char*>(saved.data()), saved.size());
	Require(text.find(" mlb=16") != std::string::npos && text.find(" mlc=8") != std::string::npos,
	        "manifest did not serialize mesh layer window fields");
	PipelineManifest loaded;
	Require(LoadManifest(saved, loaded) && loaded.pipelines.size() == 1u,
	        "manifest failed to reload mesh layer window pipeline");
	Require(loaded.pipelines[0].key.static_params.mesh_layer_base == 16u &&
	            loaded.pipelines[0].key.static_params.mesh_layer_count == 8u,
	        "manifest reloaded wrong mesh layer window values");

	PipelineManifest bad;
	ManifestModule   vs_mod {.stage = ShaderType::Vertex, .code_hash = 0x9999aaaabbbbccccull};
	vs_mod.input.emplace<ShaderVertexInputInfo>().logical_stage = ShaderType::Vertex;
	bad.modules = {vs_mod, pixel_mod};
	bad.pipelines = {pipeline};
	const auto bad_saved = SaveManifest(bad);
	PipelineManifest bad_loaded;
	Require(!LoadManifest(bad_saved, bad_loaded) || bad_loaded.pipelines.empty(),
	        "manifest accepted mesh layer window on a vertex pipeline");
}

struct MeshVulkanDevice {
	vk::detail::DynamicLoader loader;
	GraphicContext            graphics;
	std::string               gpu_name;
	bool                      skipped_llvmpipe = false;
	bool                      skipped_device   = false;
	std::string               llvmpipe_info;

	const char* Initialize() {
		if (!loader.success()) return "no usable Vulkan device (Vulkan loader unavailable)";
		const auto get_instance =
		    loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
		if (get_instance == nullptr) return "no usable Vulkan device (Vulkan loader unavailable)";
		VULKAN_HPP_DEFAULT_DISPATCHER.init(get_instance);
		const vk::ApplicationInfo    app {.pApplicationName = Name,
		                                  .apiVersion       = VULKAN_TARGET_API_VERSION};
		const vk::InstanceCreateInfo instance_info {.pApplicationInfo = &app};
		if (vk::createInstance(&instance_info, nullptr, &graphics.instance) != vk::Result::eSuccess) {
			return "no usable Vulkan device (could not create a Vulkan 1.3 instance)";
		}
		VULKAN_HPP_DEFAULT_DISPATCHER.init(graphics.instance);
		const auto devices = graphics.instance.enumeratePhysicalDevices();
		if (devices.result != vk::Result::eSuccess) {
			return "no usable Vulkan device (Vulkan device enumeration failed)";
		}

		const char*       requested = std::getenv("ANYPS5_GPU");
		const std::string filter    = Common::ToLower(requested != nullptr ? requested : "");
		std::string       names;
		bool              matched = false;
		vk::PhysicalDevice fallback;

		for (const auto candidate: devices.value) {
			const std::string name = candidate.getProperties().deviceName.data();
			names += names.empty() ? "" : ", ";
			names += name;
			if (!filter.empty() && Common::ToLower(name).find(filter) == std::string::npos) {
				continue;
			}
			matched = true;
			vk::PhysicalDeviceDriverProperties driver_props;
			vk::PhysicalDeviceProperties2      base_props {.pNext = &driver_props};
			candidate.getProperties2(&base_props);
			if (driver_props.driverID == vk::DriverId::eMesaLlvmpipe &&
			    base_props.properties.driverVersion <= VK_MAKE_API_VERSION(0, 26, 2, 4)) {
				skipped_llvmpipe = true;
				llvmpipe_info    = driver_props.driverInfo.data();
				continue;
			}
			if (base_props.properties.deviceType == vk::PhysicalDeviceType::eCpu) {
				if (!fallback) fallback = candidate;
				continue;
			}
			if (TryDevice(candidate)) return nullptr;
			skipped_device = true;
		}
		if (fallback && TryDevice(fallback)) return nullptr;
		if (fallback) skipped_device = true;
		if (!filter.empty() && !matched) {
			Require(false, std::string("ANYPS5_GPU=\"") + requested +
			                   "\" matches no Vulkan device; devices: " +
			                   (names.empty() ? "(none)" : names));
		}
		return "no usable Vulkan device";
	}

	~MeshVulkanDevice() {
		if (graphics.allocator != nullptr) graphics.DestroyAllocator();
		if (graphics.device != nullptr) graphics.device.destroy();
		if (graphics.instance != nullptr) graphics.instance.destroy();
	}

private:
	bool TryDevice(vk::PhysicalDevice physical) {
		vk::PhysicalDevicePushDescriptorPropertiesKHR push_props {};
		vk::PhysicalDeviceMeshShaderPropertiesEXT     mesh_props {.pNext = &push_props};
		vk::PhysicalDeviceDriverProperties            driver_props {.pNext = &mesh_props};
		vk::PhysicalDeviceVulkan12Properties          props12 {.pNext = &driver_props};
		vk::PhysicalDeviceVulkan11Properties          props11 {.pNext = &props12};
		vk::PhysicalDeviceProperties2                 props {.pNext = &props11};
		physical.getProperties2(&props);
		if (props.properties.apiVersion < VULKAN_TARGET_API_VERSION ||
		    std::min({props12.maxDescriptorSetUpdateAfterBindSampledImages,
		              props12.maxPerStageDescriptorUpdateAfterBindSampledImages,
		              props12.maxPerStageUpdateAfterBindResources}) <
		        Recompiler::IR::ImageHeapCapacity ||
		    props11.subgroupSize == 0u) {
			return false;
		}
		const auto families    = physical.getQueueFamilyProperties();
		const auto queue_flags = vk::QueueFlagBits::eGraphics | vk::QueueFlagBits::eCompute;
		const auto family      = std::ranges::find_if(families, [queue_flags](const auto& f) {
			return (f.queueFlags & queue_flags) == queue_flags;
		});
		if (family == families.end()) return false;

		const auto exts = physical.enumerateDeviceExtensionProperties(nullptr);
		if (exts.result != vk::Result::eSuccess) return false;
		const auto has_ext = [&](const char* name) {
			return std::ranges::any_of(exts.value, [name](const auto& p) {
				return std::string_view(p.extensionName.data()) == name;
			});
		};
		for (const char* req: {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
		                       VK_EXT_MESH_SHADER_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME,
		                       VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME}) {
			if (!has_ext(req)) return false;
		}

		const bool has_gpl_ext = has_ext(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) &&
		                         has_ext(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
		const bool has_prov_ext = has_ext(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
		const bool has_amd_info =
		    KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS &&
		    NeedsMeshLdsPadding(props.properties.vendorID, props.properties.deviceID,
		                        driver_props.driverID) &&
		    has_ext(VK_AMD_SHADER_INFO_EXTENSION_NAME);

		vk::PhysicalDeviceProvokingVertexFeaturesEXT         s_prov {};
		vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT s_gpl {.pNext = has_prov_ext ? &s_prov : nullptr};
		vk::PhysicalDeviceDepthClipEnableFeaturesEXT         s_dce {.pNext = has_gpl_ext ? &s_gpl : nullptr};
		vk::PhysicalDeviceDepthClipControlFeaturesEXT        s_dcc {.pNext = &s_dce};
		vk::PhysicalDeviceMeshShaderFeaturesEXT              s_mesh {.pNext = &s_dcc};
		vk::PhysicalDeviceRobustness2FeaturesEXT             s_rob {.pNext = &s_mesh};
		vk::PhysicalDeviceVulkan12Features                   s_v12 {.pNext = &s_rob};
		vk::PhysicalDeviceVulkan11Features                   s_v11 {.pNext = &s_v12};
		vk::PhysicalDeviceVulkan13Features                   s_v13 {.pNext = &s_v11};
		vk::PhysicalDeviceFeatures2                          s_feat {.pNext = &s_v13};
		physical.getFeatures2(&s_feat);

		if (!s_feat.features.shaderInt64 || !s_feat.features.sampleRateShading ||
		    !s_feat.features.sparseBinding || !s_feat.features.sparseResidencyBuffer ||
		    !s_feat.features.depthClamp || !s_feat.features.depthBounds || !s_rob.nullDescriptor ||
		    !s_mesh.meshShader || !s_dcc.depthClipControl || !s_dce.depthClipEnable ||
		    !s_v11.storageBuffer16BitAccess || !s_v12.storageBuffer8BitAccess ||
		    !s_v12.descriptorBindingSampledImageUpdateAfterBind ||
		    !s_v12.descriptorBindingUpdateUnusedWhilePending ||
		    !s_v12.descriptorBindingPartiallyBound || !s_v12.hostQueryReset ||
		    !s_v12.timelineSemaphore || !s_v12.bufferDeviceAddress ||
		    !s_v12.uniformBufferStandardLayout || !s_v12.shaderOutputLayer ||
		    !s_v13.synchronization2 || !s_v13.dynamicRendering || !s_v13.maintenance4) {
			return false;
		}
		if (mesh_props.maxMeshWorkGroupInvocations < 64u ||
		    mesh_props.maxMeshWorkGroupSize[0] < 64u || mesh_props.maxMeshOutputVertices < 64u ||
		    mesh_props.maxMeshOutputPrimitives < 1u || mesh_props.maxMeshOutputLayers == 0u) {
			return false;
		}

		std::vector<const char*> enabled {
		    VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
		    VK_EXT_MESH_SHADER_EXTENSION_NAME,     VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME,
		    VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME,
		};
		const bool enable_gpl =
		    PipelineLibrariesWanted() && has_gpl_ext && s_gpl.graphicsPipelineLibrary == VK_TRUE;
		const bool enable_prov = has_prov_ext && s_prov.provokingVertexLast == VK_TRUE;
		if (enable_gpl) {
			enabled.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
			enabled.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
		}
		if (enable_prov) enabled.push_back(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
		if (has_amd_info) enabled.push_back(VK_AMD_SHADER_INFO_EXTENSION_NAME);

		vk::PhysicalDeviceProvokingVertexFeaturesEXT         prov {.provokingVertexLast = VK_TRUE};
		vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl {.graphicsPipelineLibrary = VK_TRUE};
		vk::PhysicalDeviceDepthClipEnableFeaturesEXT         dce {.depthClipEnable = VK_TRUE};
		vk::PhysicalDeviceDepthClipControlFeaturesEXT        dcc {.pNext = &dce, .depthClipControl = VK_TRUE};
		vk::PhysicalDeviceMeshShaderFeaturesEXT              mesh {.pNext = &dcc, .meshShader = VK_TRUE};
		vk::PhysicalDeviceRobustness2FeaturesEXT             rob {.pNext = &mesh, .nullDescriptor = VK_TRUE};
		if (enable_gpl) {
			dce.pNext = &gpl;
			if (enable_prov) gpl.pNext = &prov;
		} else if (enable_prov) {
			dce.pNext = &prov;
		}
		vk::PhysicalDeviceVulkan12Features v12 {};
		v12.pNext                                        = &rob;
		v12.storageBuffer8BitAccess                      = VK_TRUE;
		v12.uniformBufferStandardLayout                  = VK_TRUE;
		v12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
		v12.descriptorBindingUpdateUnusedWhilePending    = VK_TRUE;
		v12.descriptorBindingPartiallyBound              = VK_TRUE;
		v12.hostQueryReset                               = VK_TRUE;
		v12.timelineSemaphore                            = VK_TRUE;
		v12.bufferDeviceAddress                          = VK_TRUE;
		v12.shaderOutputLayer                            = VK_TRUE;
		v12.shaderSampledImageArrayNonUniformIndexing    = s_v12.shaderSampledImageArrayNonUniformIndexing;
		v12.shaderStorageBufferArrayNonUniformIndexing   = s_v12.shaderStorageBufferArrayNonUniformIndexing;
		v12.descriptorBindingVariableDescriptorCount     = s_v12.descriptorBindingVariableDescriptorCount;
		v12.runtimeDescriptorArray                       = s_v12.runtimeDescriptorArray;
		vk::PhysicalDeviceVulkan11Features v11 {.pNext = &v12, .storageBuffer16BitAccess = VK_TRUE};
		vk::PhysicalDeviceVulkan13Features v13 {
		    .pNext                        = &v11,
		    .pipelineCreationCacheControl = s_v13.pipelineCreationCacheControl,
		    .synchronization2             = VK_TRUE,
		    .dynamicRendering             = VK_TRUE,
		    .maintenance4                 = VK_TRUE,
		};
		vk::PhysicalDeviceFeatures core {};
		core.sampleRateShading             = VK_TRUE;
		core.depthClamp                    = VK_TRUE;
		core.depthBounds                   = VK_TRUE;
		core.shaderStorageImageMultisample = s_feat.features.shaderStorageImageMultisample;
		core.shaderInt64                   = VK_TRUE;
		core.sparseBinding                 = VK_TRUE;
		core.sparseResidencyBuffer         = VK_TRUE;
		core.shaderSampledImageArrayDynamicIndexing = s_feat.features.shaderSampledImageArrayDynamicIndexing;
		const std::array<float, 2> priorities {1.0f, 1.0f};
		const auto                 main_family = static_cast<uint32_t>(family - families.begin());
		std::array<vk::DeviceQueueCreateInfo, 2> queue_infos {};
		queue_infos[0] = vk::DeviceQueueCreateInfo {
		    .queueFamilyIndex = main_family, .queueCount = 1, .pQueuePriorities = priorities.data()};
		uint32_t queue_count   = 1;
		uint32_t sparse_family = static_cast<uint32_t>(-1);
		uint32_t sparse_index  = 0;
		for (uint32_t index = 0; index < families.size(); index++) {
			if (index != main_family && families[index].queueCount != 0 &&
			    (families[index].queueFlags & vk::QueueFlagBits::eSparseBinding)) {
				sparse_family              = index;
				queue_infos[queue_count++] = vk::DeviceQueueCreateInfo {
				    .queueFamilyIndex = index, .queueCount = 1, .pQueuePriorities = priorities.data()};
				break;
			}
		}
		if (sparse_family == static_cast<uint32_t>(-1)) {
			if (!(families[main_family].queueFlags & vk::QueueFlagBits::eSparseBinding)) return false;
			sparse_family = main_family;
			if (families[main_family].queueCount >= 2) {
				queue_infos[0].queueCount = 2;
				sparse_index              = 1;
			}
		}
		const vk::DeviceCreateInfo create_info {
		    .pNext                   = &v13,
		    .queueCreateInfoCount    = queue_count,
		    .pQueueCreateInfos       = queue_infos.data(),
		    .enabledExtensionCount   = static_cast<uint32_t>(enabled.size()),
		    .ppEnabledExtensionNames = enabled.data(),
		    .pEnabledFeatures        = &core,
		};
		if (physical.createDevice(&create_info, nullptr, &graphics.device) != vk::Result::eSuccess) {
			return false;
		}
		VULKAN_HPP_DEFAULT_DISPATCHER.init(graphics.device);
		graphics.physical_device                 = physical;
		graphics.physical_device_properties      = props.properties;
		graphics.driver_id                       = driver_props.driverID;
		graphics.physical_device_memory_properties = physical.getMemoryProperties();
		graphics.subgroup_size                   = props11.subgroupSize;
		graphics.subgroup_supported_stages       = props11.subgroupSupportedStages;
		graphics.subgroup_supported_operations   = props11.subgroupSupportedOperations;
		graphics.max_push_descriptors            = push_props.maxPushDescriptors;
		graphics.mesh_shader_enabled             = true;
		graphics.mesh_shader_properties          = mesh_props;
		graphics.provoking_vertex_last_enabled   = enable_prov;
		graphics.pipeline_cache_lookup_enabled   = s_v13.pipelineCreationCacheControl == VK_TRUE;
		graphics.pipeline_library_enabled        = enable_gpl;
		graphics.pipeline_cache_persistent       = false;
		graphics.occlusion_queries_enabled       = true;
		if (!core.shaderStorageImageMultisample) {
			graphics.physical_device_properties.limits.storageImageSampleCounts =
			    vk::SampleCountFlagBits::e1;
		}
		if (has_amd_info) {
			graphics.fn_get_shader_info = reinterpret_cast<PFN_vkGetShaderInfoAMD>(
			    graphics.device.getProcAddr("vkGetShaderInfoAMD"));
		}
		graphics.queue_family = main_family;
		graphics.device.getQueue(graphics.queue_family, 0, &graphics.queue);
		graphics.runtime_descriptor_arrays = v12.runtimeDescriptorArray && v12.descriptorBindingVariableDescriptorCount &&
		                                     core.shaderSampledImageArrayDynamicIndexing;
		graphics.image_heap_descriptor_indexing = v12.runtimeDescriptorArray == VK_TRUE;
		graphics.sparse_buffers_enabled = true;
		graphics.sparse_family          = sparse_family;
		graphics.sparse_queue_index     = sparse_index;
		graphics.device.getQueue(sparse_family, sparse_index, &graphics.sparse_queue);
		constexpr uint64_t GiB   = uint64_t {1} << 30u;
		const uint64_t     space = graphics.physical_device_properties.limits.sparseAddressSpaceSize;
		if (space < 64 * GiB) {
			graphics.mirror_base = 0x2'0000'0000;
			graphics.mirror_size = std::min<uint64_t>(4 * GiB, space & ~(GiB - 1));
		}
		gpu_name = std::string(props.properties.deviceName.data()) + " (" +
		           driver_props.driverName.data() + ", " + driver_props.driverInfo.data() + ")";
		return true;
	}
};

std::vector<uint8_t> ReadbackVolume3D(GraphicContext& graphics, Image& image, uint32_t width,
                                      uint32_t height, uint32_t depth) {
	const vk::DeviceSize bytes = static_cast<vk::DeviceSize>(width) * height * depth * 4u;
	vk::BufferCreateInfo buffer_info {};
	buffer_info.size  = bytes;
	buffer_info.usage = vk::BufferUsageFlagBits::eTransferDst;
	const auto buffer = Checked(graphics.device.createBuffer(buffer_info), "readback buffer");
	const auto req    = graphics.device.getBufferMemoryRequirements(buffer);
	uint32_t   type   = UINT32_MAX;
	const auto wanted =
	    vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
	for (uint32_t i = 0; i < graphics.physical_device_memory_properties.memoryTypeCount; i++) {
		if (((req.memoryTypeBits >> i) & 1u) != 0u &&
		    (graphics.physical_device_memory_properties.memoryTypes[i].propertyFlags & wanted) ==
		        wanted) {
			type = i;
			break;
		}
	}
	Require(type != UINT32_MAX, "no host-visible coherent memory");
	vk::MemoryAllocateInfo alloc {.allocationSize = req.size, .memoryTypeIndex = type};
	const auto             mem = Checked(graphics.device.allocateMemory(alloc), "readback memory");
	Checked(graphics.device.bindBufferMemory(buffer, mem, 0), "bind readback buffer");

	vk::CommandPoolCreateInfo pool_info {.queueFamilyIndex = graphics.queue_family};
	const auto                pool = Checked(graphics.device.createCommandPool(pool_info), "pool");
	vk::CommandBufferAllocateInfo cmd_info {
	    .commandPool = pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1};
	const auto cmd   = Checked(graphics.device.allocateCommandBuffers(cmd_info), "cmd").front();
	const auto fence = Checked(graphics.device.createFence(vk::FenceCreateInfo {}), "fence");

	Checked(cmd.begin(vk::CommandBufferBeginInfo {.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}),
	        "cmd begin");
	const auto layout = image.backing.state.layout;
	vk::ImageMemoryBarrier2 to_src {};
	to_src.srcStageMask     = vk::PipelineStageFlagBits2::eAllCommands;
	to_src.srcAccessMask    = vk::AccessFlagBits2::eMemoryWrite;
	to_src.dstStageMask     = vk::PipelineStageFlagBits2::eTransfer;
	to_src.dstAccessMask    = vk::AccessFlagBits2::eTransferRead;
	to_src.oldLayout        = layout;
	to_src.newLayout        = vk::ImageLayout::eTransferSrcOptimal;
	to_src.image            = image.backing.image;
	to_src.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
	vk::DependencyInfo dep_src {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_src};
	cmd.pipelineBarrier2(dep_src);

	vk::BufferImageCopy copy {};
	copy.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	copy.imageExtent      = vk::Extent3D {width, height, depth};
	cmd.copyImageToBuffer(image.backing.image, vk::ImageLayout::eTransferSrcOptimal, buffer, 1,
	                      &copy);

	vk::ImageMemoryBarrier2 restore = to_src;
	restore.srcStageMask            = vk::PipelineStageFlagBits2::eTransfer;
	restore.srcAccessMask           = vk::AccessFlagBits2::eTransferRead;
	restore.dstStageMask            = vk::PipelineStageFlagBits2::eAllCommands;
	restore.dstAccessMask           = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
	restore.oldLayout               = vk::ImageLayout::eTransferSrcOptimal;
	restore.newLayout               = layout;
	vk::BufferMemoryBarrier2 host {};
	host.srcStageMask  = vk::PipelineStageFlagBits2::eTransfer;
	host.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
	host.dstStageMask  = vk::PipelineStageFlagBits2::eHost;
	host.dstAccessMask = vk::AccessFlagBits2::eHostRead;
	host.buffer        = buffer;
	host.offset        = 0;
	host.size          = bytes;
	vk::DependencyInfo dep_done {.bufferMemoryBarrierCount = 1,
	                             .pBufferMemoryBarriers    = &host,
	                             .imageMemoryBarrierCount  = 1,
	                             .pImageMemoryBarriers     = &restore};
	cmd.pipelineBarrier2(dep_done);
	Checked(cmd.end(), "cmd end");

	vk::SubmitInfo submit {.commandBufferCount = 1, .pCommandBuffers = &cmd};
	Checked(graphics.queue.submit(1, &submit, fence), "readback submit");
	Checked(graphics.device.waitForFences(1, &fence, VK_TRUE, 5000000000ull), "readback wait");

	std::vector<uint8_t> pixels(bytes);
	const auto* mapped = Checked(graphics.device.mapMemory(mem, 0, bytes), "map readback");
	std::memcpy(pixels.data(), mapped, bytes);
	graphics.device.unmapMemory(mem);

	graphics.device.destroyFence(fence);
	graphics.device.destroyCommandPool(pool);
	graphics.device.destroyBuffer(buffer);
	graphics.device.freeMemory(mem);
	return pixels;
}

void RunLayeredDrawCase(GraphicContext& graphics, uint64_t mesh_addr, uint64_t pixel_addr,
                        uint64_t rt_addr, uint32_t width, uint32_t height, uint32_t depth,
                        uint32_t base_slice, uint32_t layers, bool blend, const char* label) {
	RenderContext    renderer(graphics, {});
	CommandProcessor cp(renderer, 0);
	cp.Reset();

	auto& ctx  = cp.GetCtx();
	auto& ucfg = cp.GetUcfg();
	auto& sh   = cp.GetShCtx();

	ucfg.SetPrimitiveType(Prospero::PrimitiveType::kTriList);
	ucfg.SetGeControl({.primitive_group_size = 1u, .vertex_group_size = 3u});

	ctx.SetShaderStages(0u);
	ctx.SetClVsOutCntl((1u << 21u) | (1u << 18u));
	ctx.SetNggSubgrpCntl(1u);
	ctx.SetMaxOutputPerSubgroup(64u);
	ctx.SetGsMaxVertOut(64u);
	ctx.SetGsOutPrimType(2u);
	ctx.SetPsInputAddr(0x2000u);
	ctx.SetPsInputEna(0x2000u);
	ctx.SetShaderMask(0xfu);
	ctx.SetRenderTargetMask(0xfu);
	ctx.SetTargetOutputMode(0u, 9u);

	ctx.SetViewportXScale(0, static_cast<float>(width) * 0.5f);
	ctx.SetViewportXOffset(0, static_cast<float>(width) * 0.5f);
	ctx.SetViewportYScale(0, -static_cast<float>(height) * 0.5f);
	ctx.SetViewportYOffset(0, static_cast<float>(height) * 0.5f);
	ctx.SetViewportZScale(0, 0.5f);
	ctx.SetViewportZOffset(0, 0.5f);
	ctx.SetViewportZMin(0, 0.0f);
	ctx.SetViewportZMax(0, 1.0f);
	ctx.SetViewportTransformControl(0x43fu);
	ctx.SetClipRectRule(0xffffu);
	ctx.SetScreenScissor(0, 0, static_cast<int>(width), static_cast<int>(height));
	ctx.SetWindowScissor(0, 0, static_cast<int>(width), static_cast<int>(height), false);
	ctx.SetGenericScissor(0, 0, static_cast<int>(width), static_cast<int>(height), false);
	ctx.SetViewportScissorTL(0, 0, 0, false);
	ctx.SetViewportScissorBR(0, static_cast<int>(width), static_cast<int>(height));
	ctx.SetScanModeControl({.msaa_enable = false, .vport_scissor_enable = true});

	ctx.SetColorBase(0, {.addr = rt_addr});
	ctx.SetColorView(0, {.base_array_slice_index = base_slice,
	                     .last_array_slice_index = base_slice + layers - 1u,
	                     .current_mip_level      = 0u});
	ctx.SetColorInfo(0, {.format        = Prospero::ChannelLayout::k8_8_8_8,
	                     .channel_type  = Prospero::ChannelType::kUNorm,
	                     .channel_order = Prospero::ChannelOrder::kStandard});
	ctx.SetColorAttrib(0, {.num_samples = 0u, .num_fragments = 0u});
	ctx.SetColorAttrib2(0, {.height = height - 1u, .width = width - 1u, .num_mip_levels = 0u});
	ctx.SetColorAttrib3(0, {.depth     = depth - 1u,
	                        .tile_mode = Prospero::TileMode::kRenderTarget,
	                        .dimension = 2u});
	if (blend) {
		ctx.SetBlendControl(
		    0, {.color_srcblend       = static_cast<uint8_t>(Prospero::BlendFactor::kOne),
		        .color_comb_fcn       = static_cast<uint8_t>(Prospero::BlendOp::kAdd),
		        .color_destblend      = static_cast<uint8_t>(Prospero::BlendFactor::kOne),
		        .alpha_srcblend       = static_cast<uint8_t>(Prospero::BlendFactor::kOne),
		        .alpha_comb_fcn       = static_cast<uint8_t>(Prospero::BlendOp::kAdd),
		        .alpha_destblend      = static_cast<uint8_t>(Prospero::BlendFactor::kZero),
		        .separate_alpha_blend = true,
		        .enable               = true});
	}

	sh.SetEsShaderBase(mesh_addr);
	sh.SetGsShaderResource2({.lds_size = 1u});
	sh.SetPsShaderBase(pixel_addr);

	cp.SetNumInstances(layers);
	cp.DrawIndexAuto({.vertex_count = 3u});
	cp.BufferFlush();
	cp.BufferWait();

	auto&      textures = renderer.GetTextureCache();
	const auto image_id = textures.FindImageFromRange(rt_addr, 1u, false);
	Require(static_cast<bool>(image_id), std::string(label) + ": 3D render target not found in TextureCache");
	auto&      image  = textures.GetImage(image_id);
	const auto pixels = ReadbackVolume3D(graphics, image, width, height, depth);

	const size_t slice_bytes = static_cast<size_t>(width) * height * 4u;
	for (uint32_t z = 0; z < depth; z++) {
		const bool    inside = z >= base_slice && z < base_slice + layers;
		const uint32_t layer = inside ? z - base_slice : 0u;
		const uint8_t  exp_r = inside ? static_cast<uint8_t>(layer + 1u) : 0u;
		const uint8_t  exp_g = inside ? static_cast<uint8_t>(((layer & 7u) + 1u) * 4u) : 0u;
		const uint8_t  exp_b = inside ? static_cast<uint8_t>(((layer >> 3u) + 1u) * 16u) : 0u;
		const uint8_t  exp_a = inside ? 255u : 0u;
		const size_t   base  = static_cast<size_t>(z) * slice_bytes;
		for (uint32_t i = 0; i < width * height; i++) {
			const uint8_t r = pixels[base + i * 4u + 0u];
			const uint8_t g = pixels[base + i * 4u + 1u];
			const uint8_t b = pixels[base + i * 4u + 2u];
			const uint8_t a = pixels[base + i * 4u + 3u];
			Require(r == exp_r && g == exp_g && b == exp_b && a == exp_a,
			        std::string(label) + ": slice " + std::to_string(z) + " pixel " +
			            std::to_string(i) + " got (" + std::to_string(r) + "," + std::to_string(g) +
			            "," + std::to_string(b) + "," + std::to_string(a) + "), expected (" +
			            std::to_string(exp_r) + "," + std::to_string(exp_g) + "," +
			            std::to_string(exp_b) + "," + std::to_string(exp_a) + ")");
		}
	}
}

int DrawMeshOutputLayerWindows() {
	Common::InitializeThreads();
	Config::Initialize();
	Config::ConfigOptions opts {};
	opts.async_pipelines_enabled = false;
	Config::Load(opts);
	MeshVulkanDevice gpu;
	if (const char* why = gpu.Initialize()) {
		if (gpu.skipped_llvmpipe) {
			std::printf("%s_draw: skipped, the device has no mesh shader compiler that handles "
			            "these programs (llvmpipe %s)\n",
			            Name, gpu.llvmpipe_info.c_str());
			return 77;
		}
		if (gpu.skipped_device) {
			std::printf("%s_draw: skipped, the device lacks VK_EXT_mesh_shader, shaderOutputLayer, "
			            "or RenderContext features\n",
			            Name);
			return 77;
		}
		return NoDevice(why);
	}
	Require(gpu.graphics.CreateAllocator(), "could not create Vulkan allocator");

	constexpr uint64_t GuestBytes   = 0x400000;
	constexpr int      CpuReadWrite = 0x03;
	void*              guest        = nullptr;
	Require(sceKernelMapFlexibleMemory(&guest, GuestBytes, CpuReadWrite, 0) == 0 && guest != nullptr,
	        "could not map guest memory");
	std::memset(guest, 0, GuestBytes);

	const auto base_addr  = reinterpret_cast<uint64_t>(guest);
	const auto mesh_addr  = base_addr + 0x1000u;
	const auto pixel_addr = base_addr + 0x2000u;
	const auto rt1_addr   = base_addr + 0x100000u;
	const auto rt2_addr   = base_addr + 0x200000u;

	std::memcpy(reinterpret_cast<void*>(mesh_addr), MeshInstanceLayerProgram.data(),
	            MeshInstanceLayerProgram.size() * sizeof(uint32_t));
	std::memcpy(reinterpret_cast<void*>(pixel_addr), PixelLayerColorProgram.data(),
	            PixelLayerColorProgram.size() * sizeof(uint32_t));

	ShaderMappedData mesh_map {};
	mesh_map.type            = Prospero::ShaderBinaryType::kGs;
	mesh_map.code_size_bytes = static_cast<uint32_t>(MeshInstanceLayerProgram.size() * sizeof(uint32_t));
	ShaderMapUserData(mesh_addr, mesh_map);

	ShaderMappedData pixel_map {};
	pixel_map.type            = Prospero::ShaderBinaryType::kPs;
	pixel_map.code_size_bytes = static_cast<uint32_t>(PixelLayerColorProgram.size() * sizeof(uint32_t));
	ShaderMapUserData(pixel_addr, pixel_map);

	const uint32_t hw_limit = gpu.graphics.mesh_shader_properties.maxMeshOutputLayers;
	RunLayeredDrawCase(gpu.graphics, mesh_addr, pixel_addr, rt1_addr, 16u, 16u, 32u, 0u, 32u, false,
	                   "volume-32-hw-limit");

	gpu.graphics.mesh_shader_properties.maxMeshOutputLayers = std::min(4u, hw_limit);
	RunLayeredDrawCase(gpu.graphics, mesh_addr, pixel_addr, rt2_addr, 16u, 16u, 20u, 2u, 17u, true,
	                   "volume-17-offset-blend-limit4");
	gpu.graphics.mesh_shader_properties.maxMeshOutputLayers = hw_limit;

	Require(sceKernelMunmap(base_addr, GuestBytes) == 0, "could not unmap guest memory");
	std::printf("%s_draw: ok, hw_max_mesh_output_layers=%u gpl=%s on %s\n", Name, hw_limit,
	            gpu.graphics.pipeline_library_enabled && PipelineLibrariesWanted() ? "on" : "off",
	            gpu.gpu_name.c_str());
	return 0;
}

}

extern "C" int RunKytyMeshOutputLayerWindowsTest(int argc, char** argv) {
	if (argc > 1 && std::strcmp(argv[1], "draw") == 0) return DrawMeshOutputLayerWindows();
	VerifyCodegenAndManifest();
	std::printf("%s: ok\n", Name);
	return 0;
}
