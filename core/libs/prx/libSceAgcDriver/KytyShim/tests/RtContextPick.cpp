#include "TestVulkanDevice.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "graphics/host_gpu/renderer/pipeline/descriptorHeap.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/backend/spirv/spirvEmitterRayQueryShared.h"

#include <spirv-tools/libspirv.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace Emit       = Recompiler::Spirv::Emitter;
namespace Rq         = Recompiler::Spirv::Emitter::RayQueryEmit;

constexpr const char* Name        = "kyty_shim_rt_context_pick";
constexpr int         SkippedExit = 77;
constexpr uint32_t    Lanes       = 64;
constexpr uint32_t    LaneWords   = 10;
constexpr uint32_t    LaneBase    = 4;
constexpr uint32_t    Entries     = 4;
constexpr uint32_t    Miss        = 0xffffffffu;
constexpr uint32_t    NoHit       = 0xfffffffeu;
constexpr uint32_t    NoDistance  = 0xffffffffu;
constexpr uint64_t    HeaderA     = 0x10001000ull;
constexpr uint64_t    HeaderB     = 0x10002000ull;
constexpr uint64_t    HeaderStale = 0x10003000ull;
constexpr uint64_t    HeaderNone  = 0x10004000ull;
constexpr uint32_t    IndexA      = 11;
constexpr uint32_t    IndexB      = 22;

uint32_t g_failures = 0;

void Require(bool value, const std::string& what) {
	if (value) return;
	std::fprintf(stderr, "%s: %s\n", Name, what.c_str());
	std::exit(1);
}

void Check(bool value, const std::string& what) {
	if (value) return;
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, what.c_str());
	++g_failures;
}

template <class T>
T Checked(vk::ResultValue<T> result, const char* what) {
	Require(result.result == vk::Result::eSuccess, std::string(what) + " failed: " + vk::to_string(result.result));
	return result.value;
}

void Checked(vk::Result result, const char* what) {
	Require(result == vk::Result::eSuccess, std::string(what) + " failed: " + vk::to_string(result));
}

struct Gpu {
	vk::Instance                       instance;
	vk::PhysicalDevice                 physical;
	vk::PhysicalDeviceProperties       properties {};
	vk::DriverId                       driver_id {};
	vk::Device                         device;
	vk::Queue                          queue;
	uint32_t                           family = 0;
	vk::PhysicalDeviceMemoryProperties memory;
	uint32_t                           scratch_alignment = 256;
};

int NoDevice(const char* why) {
	const char* required = std::getenv("ANYPS5_REQUIRE_VULKAN");
	Require(required == nullptr || std::strcmp(required, "1") != 0, std::string("ANYPS5_REQUIRE_VULKAN=1 and ") + why);
	std::printf("%s: skipped, %s\n", Name, why);
	return SkippedExit;
}

std::optional<Gpu> OpenGpu(const char*& why) {
	static const vk::detail::DynamicLoader loader;
	if (!loader.success()) {
		why = "the Vulkan loader is missing";
		return std::nullopt;
	}
	auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
	dispatch.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
	vk::ApplicationInfo application;
	application.apiVersion = VK_API_VERSION_1_3;
	vk::InstanceCreateInfo instance_info;
	instance_info.pApplicationInfo = &application;
	const auto created             = vk::createInstance(instance_info);
	if (created.result != vk::Result::eSuccess) {
		why = "no Vulkan 1.3 instance";
		return std::nullopt;
	}
	Gpu gpu;
	gpu.instance = created.value;
	dispatch.init(gpu.instance);
	const std::array<const char*, 3> extensions {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME,
	                                             VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME};
	for (const auto candidate: KytyShimTests::SelectPhysicalDevicesForFixture(
	         Checked(gpu.instance.enumeratePhysicalDevices(), "device enumeration"))) {
		if (candidate.getProperties().apiVersion < VK_API_VERSION_1_3) continue;
		const auto available = Checked(candidate.enumerateDeviceExtensionProperties(), "extension enumeration");
		const bool has_all   = std::ranges::all_of(extensions, [&](const char* name) {
            return std::ranges::any_of(available, [&](const auto& each) { return std::strcmp(each.extensionName, name) == 0; });
        });
		if (!has_all) continue;
		const auto families = candidate.getQueueFamilyProperties();
		const auto compute  = std::ranges::find_if(families, [](const auto& queue) {
            return static_cast<bool>(queue.queueFlags & vk::QueueFlagBits::eCompute);
        });
		if (compute == families.end()) continue;
		vk::PhysicalDeviceRayQueryFeaturesKHR              ray_query;
		vk::PhysicalDeviceAccelerationStructureFeaturesKHR structures;
		vk::PhysicalDeviceVulkan12Features                 features12;
		vk::PhysicalDeviceFeatures2                        features;
		structures.pNext = &ray_query;
		features12.pNext = &structures;
		features.pNext   = &features12;
		candidate.getFeatures2(&features);
		if (!ray_query.rayQuery || !structures.accelerationStructure || !features12.bufferDeviceAddress ||
		    !features12.timelineSemaphore || !features.features.shaderInt64) {
			continue;
		}
		gpu.physical = candidate;
		gpu.family   = static_cast<uint32_t>(compute - families.begin());
		break;
	}
	if (!gpu.physical) {
		gpu.instance.destroy();
		why = "no Vulkan 1.3 device with ray queries, acceleration structures, 64-bit integers and buffer device addresses";
		return std::nullopt;
	}
	std::printf("%s: device %s\n", Name, gpu.physical.getProperties().deviceName.data());
	vk::PhysicalDeviceRayQueryFeaturesKHR              enable_query;
	vk::PhysicalDeviceAccelerationStructureFeaturesKHR enable_structures;
	vk::PhysicalDeviceVulkan12Features                 enable12;
	vk::PhysicalDeviceFeatures2                        enable;
	enable_query.rayQuery                  = VK_TRUE;
	enable_structures.accelerationStructure = VK_TRUE;
	enable_structures.pNext                = &enable_query;
	enable12.bufferDeviceAddress           = VK_TRUE;
	enable12.timelineSemaphore             = VK_TRUE;
	enable12.pNext                         = &enable_structures;
	enable.features.shaderInt64            = VK_TRUE;
	enable.pNext                           = &enable12;
	const float               priority     = 1.0f;
	vk::DeviceQueueCreateInfo queue_info;
	queue_info.queueFamilyIndex = gpu.family;
	queue_info.queueCount       = 1;
	queue_info.pQueuePriorities = &priority;
	vk::DeviceCreateInfo device_info;
	device_info.pNext                   = &enable;
	device_info.queueCreateInfoCount    = 1;
	device_info.pQueueCreateInfos       = &queue_info;
	device_info.enabledExtensionCount   = static_cast<uint32_t>(extensions.size());
	device_info.ppEnabledExtensionNames = extensions.data();
	gpu.device                          = Checked(gpu.physical.createDevice(device_info), "device creation");
	dispatch.init(gpu.device);
	gpu.queue  = gpu.device.getQueue(gpu.family, 0);
	gpu.memory = gpu.physical.getMemoryProperties();
	vk::PhysicalDeviceDriverProperties                   driver_properties;
	vk::PhysicalDeviceAccelerationStructurePropertiesKHR structure_properties;
	vk::PhysicalDeviceProperties2                        properties;
	structure_properties.pNext = &driver_properties;
	properties.pNext           = &structure_properties;
	gpu.physical.getProperties2(&properties);
	gpu.properties        = properties.properties;
	gpu.driver_id         = driver_properties.driverID;
	gpu.scratch_alignment = std::max(structure_properties.minAccelerationStructureScratchOffsetAlignment, 1u);
	return gpu;
}

struct HostBuffer {
	vk::Buffer        buffer;
	vk::DeviceMemory  memory;
	void*             mapped  = nullptr;
	uint64_t          bytes   = 0;
	vk::DeviceAddress address = 0;
};

HostBuffer CreateBuffer(const Gpu& gpu, uint64_t bytes, vk::BufferUsageFlags usage) {
	HostBuffer           result;
	vk::BufferCreateInfo info;
	result.bytes  = std::max<uint64_t>((bytes + 255u) & ~uint64_t {255u}, 256u);
	info.size     = result.bytes;
	info.usage    = usage | vk::BufferUsageFlagBits::eShaderDeviceAddress;
	result.buffer = Checked(gpu.device.createBuffer(info), "buffer creation");
	const auto needs = gpu.device.getBufferMemoryRequirements(result.buffer);
	const auto flags = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
	for (uint32_t type = 0; type < gpu.memory.memoryTypeCount && !result.memory; type++) {
		if ((needs.memoryTypeBits >> type & 1u) == 0u || (gpu.memory.memoryTypes[type].propertyFlags & flags) != flags) continue;
		vk::MemoryAllocateFlagsInfo allocate_flags;
		allocate_flags.flags = vk::MemoryAllocateFlagBits::eDeviceAddress;
		vk::MemoryAllocateInfo allocate;
		allocate.pNext           = &allocate_flags;
		allocate.allocationSize  = needs.size;
		allocate.memoryTypeIndex = type;
		result.memory            = Checked(gpu.device.allocateMemory(allocate), "memory allocation");
	}
	Require(static_cast<bool>(result.memory), "the device has no host-visible memory for a buffer");
	Checked(gpu.device.bindBufferMemory(result.buffer, result.memory, 0), "buffer binding");
	result.mapped = Checked(gpu.device.mapMemory(result.memory, 0, VK_WHOLE_SIZE), "buffer mapping");
	std::memset(result.mapped, 0, result.bytes);
	vk::BufferDeviceAddressInfo address_info;
	address_info.buffer = result.buffer;
	result.address      = gpu.device.getBufferAddress(address_info);
	return result;
}

void DestroyBuffer(const Gpu& gpu, HostBuffer& buffer) {
	gpu.device.unmapMemory(buffer.memory);
	gpu.device.destroyBuffer(buffer.buffer);
	gpu.device.freeMemory(buffer.memory);
}

struct Structure {
	HostBuffer                   storage;
	HostBuffer                   scratch;
	vk::AccelerationStructureKHR handle;
	vk::DeviceAddress            address = 0;
};

constexpr auto BuildInput = vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR;

void Build(const Gpu& gpu, vk::CommandBuffer command, Structure& structure, vk::AccelerationStructureTypeKHR type,
           const vk::AccelerationStructureGeometryKHR& geometry) {
	vk::AccelerationStructureBuildGeometryInfoKHR info;
	info.type          = type;
	info.flags         = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace;
	info.mode          = vk::BuildAccelerationStructureModeKHR::eBuild;
	info.geometryCount = 1;
	info.pGeometries   = &geometry;
	const uint32_t primitives = 1;
	vk::AccelerationStructureBuildSizesInfoKHR sizes;
	gpu.device.getAccelerationStructureBuildSizesKHR(vk::AccelerationStructureBuildTypeKHR::eDevice, &info, &primitives, &sizes);
	structure.storage = CreateBuffer(gpu, sizes.accelerationStructureSize, vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR);
	structure.scratch = CreateBuffer(gpu, sizes.buildScratchSize + gpu.scratch_alignment, vk::BufferUsageFlagBits::eStorageBuffer);
	vk::AccelerationStructureCreateInfoKHR create;
	create.buffer    = structure.storage.buffer;
	create.size      = sizes.accelerationStructureSize;
	create.type      = type;
	structure.handle = Checked(gpu.device.createAccelerationStructureKHR(create), "acceleration structure creation");
	vk::AccelerationStructureDeviceAddressInfoKHR address_info;
	address_info.accelerationStructure = structure.handle;
	structure.address                  = gpu.device.getAccelerationStructureAddressKHR(address_info);
	info.dstAccelerationStructure      = structure.handle;
	info.scratchData.deviceAddress =
	    (structure.scratch.address + gpu.scratch_alignment - 1u) & ~vk::DeviceAddress {gpu.scratch_alignment - 1u};
	vk::AccelerationStructureBuildRangeInfoKHR range;
	range.primitiveCount = 1;
	const auto* ranges   = &range;
	command.buildAccelerationStructuresKHR(1, &info, &ranges);
	vk::MemoryBarrier barrier;
	barrier.srcAccessMask = vk::AccessFlagBits::eAccelerationStructureWriteKHR;
	barrier.dstAccessMask = vk::AccessFlagBits::eAccelerationStructureReadKHR;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
	                        vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR | vk::PipelineStageFlagBits::eComputeShader, {},
	                        1, &barrier, 0, nullptr, 0, nullptr);
}

void DestroyStructure(const Gpu& gpu, Structure& structure) {
	gpu.device.destroyAccelerationStructureKHR(structure.handle);
	DestroyBuffer(gpu, structure.storage);
	DestroyBuffer(gpu, structure.scratch);
}

std::vector<uint32_t> BuildModule() {
	Recompiler::IR::Program program;
	program.stage = ShaderType::Compute;
	const ShaderComputeInputInfo compute {};
	Recompiler::Spirv::Profile   profile;
	Emit::EmitterState           state(program, {.compute = &compute}, profile);
	auto&                        builder = state.builder;
	builder.RequireVersion(0x00010600u);
	builder.RequireCapability(spv::CapabilityShader);
	builder.RequireCapability(spv::CapabilityInt64);
	builder.RequireCapability(spv::CapabilityRayQueryKHR);
	builder.RequireCapability(spv::CapabilityPhysicalStorageBufferAddresses);
	builder.RequireExtension("SPV_KHR_ray_query");
	builder.AddMemoryModel(spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450);
	const auto u32           = Emit::TypeU32(state);
	const auto u64           = Emit::TypeU64(state);
	const auto boolean       = Emit::TypeBool(state);
	const auto f32           = Emit::TypeF32(state);
	const auto vec3          = Emit::TypeF32Vector(state, 3);
	const auto function      = builder.AllocateId();
	const auto global_type   = Emit::TypeU32Vector(state, 3);
	const auto input_pointer = builder.Type(spv::OpTypePointer, spv::StorageClassInput, global_type);
	const auto global_id     = builder.DefineGlobalVariable(input_pointer, spv::StorageClassInput);
	builder.AddAnnotation(spv::OpDecorate, global_id, spv::DecorationBuiltIn, spv::BuiltInGlobalInvocationId);
	const auto array_type = builder.Type(spv::OpTypeRuntimeArray, u32);
	builder.AddAnnotation(spv::OpDecorate, array_type, spv::DecorationArrayStride, 4u);
	const auto buffer_type = builder.Type(spv::OpTypeStruct, array_type);
	builder.AddAnnotation(spv::OpDecorate, buffer_type, spv::DecorationBlock);
	builder.AddAnnotation(spv::OpMemberDecorate, buffer_type, 0u, spv::DecorationOffset, 0u);
	const auto buffer_pointer = builder.Type(spv::OpTypePointer, spv::StorageClassStorageBuffer, buffer_type);
	const auto buffer         = builder.DefineGlobalVariable(buffer_pointer, spv::StorageClassStorageBuffer);
	builder.AddAnnotation(spv::OpDecorate, buffer, spv::DecorationDescriptorSet, 0u);
	builder.AddAnnotation(spv::OpDecorate, buffer, spv::DecorationBinding, 0u);
	const auto word_pointer = builder.Type(spv::OpTypePointer, spv::StorageClassStorageBuffer, u32);
	const auto query_type   = builder.Type(spv::OpTypeRayQueryKHR);
	const auto query_pointer = builder.Type(spv::OpTypePointer, spv::StorageClassPrivate, query_type);
	const std::array<uint32_t, 2> queries {builder.DefineGlobalVariable(query_pointer, spv::StorageClassPrivate),
	                                       builder.DefineGlobalVariable(query_pointer, spv::StorageClassPrivate)};
	builder.AddEntryPoint(spv::ExecutionModelGLCompute, function, "main", {global_id});
	builder.AddExecutionMode(function, spv::ExecutionModeLocalSize, Lanes, 1u, 1u);
	builder.AddFunction(spv::OpFunction, Emit::TypeVoid(state), function, spv::FunctionControlMaskNone, Emit::TypeFunction(state));
	Emit::EmitLabel(state, builder.AllocateId());
	const auto invocation = Emit::Unary(state, spv::OpLoad, global_type, global_id);
	const auto lane       = builder.AllocateId();
	builder.AddFunction(spv::OpCompositeExtract, u32, lane, invocation, 0u);
	const auto word = [&](uint32_t position) {
		const auto pointer = builder.AllocateId();
		builder.AddFunction(spv::OpAccessChain, word_pointer, pointer, buffer, Emit::ConstantU32(state, 0), position);
		return pointer;
	};
	const auto lane_word = [&](uint32_t offset) {
		const auto first = Emit::Binary(state, spv::OpIMul, u32, lane, Emit::ConstantU32(state, LaneWords));
		return word(Emit::Binary(state, spv::OpIAdd, u32, first, Emit::ConstantU32(state, LaneBase + offset)));
	};
	const auto context = Emit::PackU64(state, Emit::Unary(state, spv::OpLoad, u32, word(Emit::ConstantU32(state, 0))),
	                                   Emit::Unary(state, spv::OpLoad, u32, word(Emit::ConstantU32(state, 1))));
	const auto range_start = Emit::Unary(state, spv::OpBitcast, f32, Emit::Unary(state, spv::OpLoad, u32, lane_word(4)));
	const auto range_end   = Emit::Unary(state, spv::OpBitcast, f32, Emit::Unary(state, spv::OpLoad, u32, lane_word(5)));
	const auto result_type = Emit::TypeU32Vector(state, 2);
	const auto absent      = builder.Constant(spv::OpConstantComposite, result_type, Emit::ConstantU32(state, Miss),
	                                     Emit::ConstantU32(state, NoDistance));
	const auto no_hit      = builder.Constant(spv::OpConstantComposite, result_type, Emit::ConstantU32(state, NoHit),
	                                     Emit::ConstantU32(state, NoDistance));
	const auto run_query = [&](uint32_t position, uint32_t query) {
		const auto header = Emit::PackU64(state, Emit::Unary(state, spv::OpLoad, u32, lane_word(position)),
		                                  Emit::Unary(state, spv::OpLoad, u32, lane_word(position + 1)));
		const auto chosen = Rq::PickContext(state, Emit::ConstantBool(state, true), context, header, Entries);
		const auto found  = Emit::Binary(state, spv::OpINotEqual, boolean, chosen, Emit::ConstantU64(state, 0));
		return Emit::EmitValueOrDefaultIfCondition(state, found, result_type, absent, [&] {
			const auto tlas      = Rq::LoadAddressU64(state, Rq::AddressPlus(state, chosen, Rq::ContextTlas));
			const auto structure = Emit::Unary(state, spv::OpConvertUToAccelerationStructureKHR,
			                                   builder.Type(spv::OpTypeAccelerationStructureKHR), tlas);
			const auto zero      = Emit::ConstantF32Value(state, 0.0f);
			const auto origin    = builder.AllocateId();
			builder.AddFunction(spv::OpCompositeConstruct, vec3, origin, zero, zero, zero);
			const auto direction = builder.AllocateId();
			builder.AddFunction(spv::OpCompositeConstruct, vec3, direction, zero, zero, Emit::ConstantF32Value(state, 1.0f));
			builder.AddFunction(spv::OpRayQueryInitializeKHR, query, structure, Emit::ConstantU32(state, spv::RayFlagsOpaqueKHRMask),
			                    Emit::ConstantU32(state, 0xffu), origin, range_start, direction, range_end);
			const auto proceed = builder.AllocateId();
			builder.AddFunction(spv::OpRayQueryProceedKHR, boolean, proceed, query);
			const auto type = builder.AllocateId();
			builder.AddFunction(spv::OpRayQueryGetIntersectionTypeKHR, u32, type, query, Emit::ConstantU32(state, 1));
			const auto hit = Emit::Binary(state, spv::OpINotEqual, boolean, type, Emit::ConstantU32(state, 0));
			return Emit::EmitValueOrDefaultIfCondition(state, hit, result_type, no_hit, [&] {
				const auto custom = builder.AllocateId();
				builder.AddFunction(spv::OpRayQueryGetIntersectionInstanceCustomIndexKHR, Emit::TypeI32(state), custom, query,
				                    Emit::ConstantU32(state, 1));
				const auto distance = builder.AllocateId();
				builder.AddFunction(spv::OpRayQueryGetIntersectionTKHR, f32, distance, query, Emit::ConstantU32(state, 1));
				const auto result = builder.AllocateId();
				builder.AddFunction(spv::OpCompositeConstruct, result_type, result,
				                    Emit::Unary(state, spv::OpBitcast, u32, custom), Emit::Unary(state, spv::OpBitcast, u32, distance));
				return result;
			});
		});
	};
	for (uint32_t at = 0; at < queries.size(); at++) {
		const auto result   = run_query(at * 2, queries[at]);
		const auto identity = builder.AllocateId();
		const auto distance = builder.AllocateId();
		builder.AddFunction(spv::OpCompositeExtract, u32, identity, result, 0u);
		builder.AddFunction(spv::OpCompositeExtract, u32, distance, result, 1u);
		builder.AddFunction(spv::OpStore, lane_word(6 + at * 2), identity);
		builder.AddFunction(spv::OpStore, lane_word(7 + at * 2), distance);
	}
	builder.AddFunction(spv::OpReturn);
	builder.AddFunction(spv::OpFunctionEnd);
	auto                 words = builder.Build();
	uint32_t             native_queries = 0;
	for (size_t at = 5; at < words.size();) {
		const auto count = words[at] >> 16u;
		Require(count != 0 && at + count <= words.size(), "the context pick program has a malformed SPIR-V instruction");
		if ((words[at] & 0xffffu) == spv::OpRayQueryInitializeKHR) native_queries++;
		at += count;
	}
	Require(native_queries == 2, "the context pick program does not contain both native ray queries");
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
		messages += message;
		messages += '\n';
	});
	Require(tools.Validate(words), "the context pick program is not valid SPIR-V: " + messages);
	return words;
}

void WriteEntry(uint8_t* table, uint32_t index, uint64_t header, uint64_t tlas, uint32_t valid) {
	auto* entry = table + uint64_t {index} * Rq::ContextStride;
	std::memcpy(entry + Rq::ContextHeader, &header, sizeof(header));
	std::memcpy(entry + Rq::ContextTlas, &tlas, sizeof(tlas));
	std::memcpy(entry + Rq::ContextValid, &valid, sizeof(valid));
}

vk::AccelerationStructureInstanceKHR Instance(uint64_t blas, float depth, uint32_t custom) {
	vk::AccelerationStructureInstanceKHR instance;
	instance.transform.matrix[0][0]               = 1.0f;
	instance.transform.matrix[1][1]               = 1.0f;
	instance.transform.matrix[2][2]               = 1.0f;
	instance.transform.matrix[2][3]               = depth;
	instance.instanceCustomIndex                  = custom;
	instance.mask                                 = 0xffu;
	instance.flags                                = static_cast<VkGeometryInstanceFlagsKHR>(
        vk::GeometryInstanceFlagBitsKHR::eTriangleFacingCullDisable | vk::GeometryInstanceFlagBitsKHR::eForceOpaque);
	instance.accelerationStructureReference       = blas;
	return instance;
}

struct QueryCase {
	uint64_t                first;
	uint64_t                second;
	float                   min_distance;
	float                   max_distance;
	std::array<uint32_t, 2> expected;
	std::array<uint32_t, 2> swapped;
};

void Run(const Gpu& gpu) {
	const auto words = BuildModule();

	constexpr std::array<float, 9> vertices {-1.0f, -1.0f, 0.0f, 1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f};
	auto vertex_buffer = CreateBuffer(gpu, sizeof(vertices), BuildInput);
	std::memcpy(vertex_buffer.mapped, vertices.data(), sizeof(vertices));
	vk::AccelerationStructureGeometryKHR triangles;
	triangles.geometryType                                = vk::GeometryTypeKHR::eTriangles;
	triangles.flags                                       = vk::GeometryFlagBitsKHR::eOpaque;
	triangles.geometry.triangles                          = vk::AccelerationStructureGeometryTrianglesDataKHR {};
	triangles.geometry.triangles.vertexFormat             = vk::Format::eR32G32B32Sfloat;
	triangles.geometry.triangles.vertexData.deviceAddress = vertex_buffer.address;
	triangles.geometry.triangles.vertexStride             = sizeof(float) * 3;
	triangles.geometry.triangles.maxVertex                = 2;
	triangles.geometry.triangles.indexType                = vk::IndexType::eNoneKHR;

	vk::CommandPoolCreateInfo pool_info;
	pool_info.queueFamilyIndex = gpu.family;
	const auto command_pool    = Checked(gpu.device.createCommandPool(pool_info), "command pool creation");
	vk::CommandBufferAllocateInfo command_info;
	command_info.commandPool        = command_pool;
	command_info.level              = vk::CommandBufferLevel::ePrimary;
	command_info.commandBufferCount = 2;
	std::array<vk::CommandBuffer, 2> commands;
	Checked(gpu.device.allocateCommandBuffers(&command_info, commands.data()), "command buffer allocation");
	auto command = commands[0];
	vk::CommandBufferBeginInfo begin;
	begin.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
	Checked(command.begin(begin), "command buffer begin");

	Structure blas;
	Build(gpu, command, blas, vk::AccelerationStructureTypeKHR::eBottomLevel, triangles);
	std::array<Structure, 2>  tlases;
	std::array<HostBuffer, 2> instance_buffers;
	const std::array<std::pair<float, uint32_t>, 2> placed {{{1.0f, IndexA}, {2.0f, IndexB}}};
	for (size_t at = 0; at < tlases.size(); at++) {
		instance_buffers[at] = CreateBuffer(gpu, sizeof(vk::AccelerationStructureInstanceKHR), BuildInput);
		const auto instance  = Instance(blas.address, placed[at].first, placed[at].second);
		std::memcpy(instance_buffers[at].mapped, &instance, sizeof(instance));
		vk::AccelerationStructureGeometryKHR instances;
		instances.geometryType                       = vk::GeometryTypeKHR::eInstances;
		instances.geometry.instances                 = vk::AccelerationStructureGeometryInstancesDataKHR {};
		instances.geometry.instances.arrayOfPointers = VK_FALSE;
		instances.geometry.instances.data.deviceAddress = instance_buffers[at].address;
		Build(gpu, command, tlases[at], vk::AccelerationStructureTypeKHR::eTopLevel, instances);
	}

	auto  table = CreateBuffer(gpu, uint64_t {Entries} * Rq::ContextStride, vk::BufferUsageFlagBits::eStorageBuffer);
	auto* bytes = static_cast<uint8_t*>(table.mapped);
	WriteEntry(bytes, 0, HeaderA, tlases[0].address, 1);
	WriteEntry(bytes, 1, HeaderB, tlases[1].address, 1);
	WriteEntry(bytes, 2, HeaderStale, tlases[0].address, 0);
	WriteEntry(bytes, 3, HeaderA, tlases[1].address, 1);

	auto  data   = CreateBuffer(gpu, (LaneBase + Lanes * LaneWords) * sizeof(uint32_t), vk::BufferUsageFlagBits::eStorageBuffer);
	auto* values = static_cast<uint32_t*>(data.mapped);
	values[0]    = static_cast<uint32_t>(table.address);
	values[1]    = static_cast<uint32_t>(table.address >> 32u);
	const std::array<QueryCase, 8> cases {{
	    {HeaderA, HeaderB, 0.001f, 3.0f, {IndexA, IndexB}, {IndexB, IndexA}},
	    {HeaderA, HeaderB, 0.001f, 1.5f, {IndexA, NoHit}, {NoHit, IndexA}},
	    {HeaderA, HeaderB, 1.5f, 3.0f, {NoHit, IndexB}, {IndexB, NoHit}},
	    {HeaderA, HeaderB, 2.5f, 3.0f, {NoHit, NoHit}, {NoHit, NoHit}},
	    {HeaderA, HeaderA, 0.001f, 3.0f, {IndexA, IndexA}, {IndexB, IndexB}},
	    {HeaderB, HeaderB, 0.001f, 3.0f, {IndexB, IndexB}, {IndexA, IndexA}},
	    {HeaderStale, HeaderA, 0.001f, 3.0f, {Miss, IndexA}, {Miss, IndexB}},
	    {HeaderNone, HeaderB, 0.001f, 3.0f, {Miss, IndexB}, {Miss, IndexA}},
	}};
	for (uint32_t lane = 0; lane < Lanes; lane++) {
		const auto& test_case = cases[lane % cases.size()];
		const auto  base      = LaneBase + lane * LaneWords;
		values[base + 0]     = static_cast<uint32_t>(test_case.first);
		values[base + 1]     = static_cast<uint32_t>(test_case.first >> 32u);
		values[base + 2]     = static_cast<uint32_t>(test_case.second);
		values[base + 3]     = static_cast<uint32_t>(test_case.second >> 32u);
		values[base + 4]     = std::bit_cast<uint32_t>(test_case.min_distance);
		values[base + 5]     = std::bit_cast<uint32_t>(test_case.max_distance);
		for (uint32_t offset = 6; offset < LaneWords; offset++) values[base + offset] = 0x12345678u;
	}

	struct SignalOnExit {
		GraphicContext&  graphics;
		MasterSemaphore& semaphore;
		~SignalOnExit() {
			const vk::SemaphoreSignalInfo info {.semaphore = semaphore.Handle(), .value = semaphore.CurrentTick()};
			if (graphics.device.signalSemaphore(&info) != vk::Result::eSuccess) {
				std::fprintf(stderr, "%s: FAILED: could not signal the semaphore\n", Name);
				std::_Exit(1);
			}
		}
	};

	GraphicContext graphics;
	graphics.physical_device            = gpu.physical;
	graphics.device                     = gpu.device;
	graphics.physical_device_properties = gpu.properties;
	graphics.driver_id                  = gpu.driver_id;
	graphics.ray_query_enabled          = true;
	graphics.queue_family               = gpu.family;
	graphics.queue                      = gpu.queue;
	graphics.max_push_descriptors       = 0;

	MasterSemaphore    master_semaphore(graphics);
	DescriptorHeap     heap(graphics, master_semaphore);
	const SignalOnExit signal_on_exit {graphics, master_semaphore};
	Require((graphics.ray_query_layout != nullptr) == (graphics.driver_id == vk::DriverId::eAmdProprietary),
	        "ray_query_layout does not match the Vulkan driver");

	vk::ShaderModuleCreateInfo module_info;
	module_info.codeSize = words.size() * sizeof(uint32_t);
	module_info.pCode    = words.data();
	const auto module    = Checked(gpu.device.createShaderModule(module_info), "module creation");

	ShaderModule shader;
	shader.info.stage          = ShaderType::Compute;
	shader.info.info.ray_query = true;
	shader.info.bindings.descriptor_mask =
	    uint64_t {1} << static_cast<uint32_t>(Recompiler::IR::DescriptorBindingKind::Buffers);
	shader.info.bindings.descriptor_counts[static_cast<size_t>(Recompiler::IR::DescriptorBindingKind::Buffers)] = 1;
	shader.spirv_words = static_cast<uint32_t>(words.size());
	shader.module      = module;

	PipelineCache::Pipeline pipeline;
	Checked(CreateComputePipeline(graphics, pipeline, shader, nullptr, ComputePipelineCacheMode::Full),
	        "pipeline creation");
	Require(pipeline.uses_ray_query && !pipeline.uses_push_descriptors && static_cast<bool>(pipeline.pipeline),
	        "the ray-query pipeline did not keep its descriptor layout");

	const vk::DescriptorPoolSize pool_size {vk::DescriptorType::eStorageBuffer, 1u};
	vk::DescriptorPoolCreateInfo descriptor_pool_info;
	descriptor_pool_info.maxSets       = 1;
	descriptor_pool_info.poolSizeCount = 1;
	descriptor_pool_info.pPoolSizes    = &pool_size;
	const auto descriptor_pool         = Checked(gpu.device.createDescriptorPool(descriptor_pool_info), "descriptor pool creation");
	vk::DescriptorSetAllocateInfo allocate;
	allocate.descriptorPool     = descriptor_pool;
	allocate.descriptorSetCount = 1;
	allocate.pSetLayouts        = &pipeline.descriptor_set_layout;
	vk::DescriptorSet set;
	Checked(gpu.device.allocateDescriptorSets(&allocate, &set), "descriptor set allocation");
	const vk::DescriptorBufferInfo buffer_info {data.buffer, 0u, VK_WHOLE_SIZE};
	vk::WriteDescriptorSet write;
	write.dstSet          = set;
	write.dstBinding      = 0;
	write.descriptorCount = 1;
	write.descriptorType  = vk::DescriptorType::eStorageBuffer;
	write.pBufferInfo     = &buffer_info;
	gpu.device.updateDescriptorSets(1, &write, 0, nullptr);

	command.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline.pipeline_layout, 0, 1, &set, 0, nullptr);
	command.dispatch(1, 1, 1);
	vk::MemoryBarrier barrier;
	barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	barrier.dstAccessMask = vk::AccessFlagBits::eHostRead;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eHost, {}, 1, &barrier, 0, nullptr, 0,
	                        nullptr);
	Checked(command.end(), "command buffer end");
	vk::SubmitInfo submit;
	submit.commandBufferCount = 1;
	submit.pCommandBuffers    = &command;
	Checked(gpu.queue.submit(1, &submit, nullptr), "submission");
	Checked(gpu.queue.waitIdle(), "queue wait");

	const auto verify = [&](bool swapped) {
		uint32_t changed = 0;
		for (uint32_t lane = 0; lane < Lanes; lane++) {
			const auto& test_case = cases[lane % cases.size()];
			const auto  base      = LaneBase + lane * LaneWords;
			for (uint32_t at = 0; at < 2; at++) {
				const auto expected = swapped ? test_case.swapped[at] : test_case.expected[at];
				const auto got      = values[base + 6 + at * 2];
				const auto distance = values[base + 7 + at * 2];
				const auto where    = std::string(swapped ? "swapped" : "normal") + " lane " + std::to_string(lane) +
				                   " query " + std::to_string(at);
				Check(got == expected, where + " identity: expected " + std::to_string(expected) + ", got " + std::to_string(got));
				if (swapped && got != test_case.expected[at]) changed++;
				if (expected == IndexA || expected == IndexB) {
					const auto actual = std::bit_cast<float>(distance);
					const auto wanted = expected == IndexA ? 1.0f : 2.0f;
					Check(std::isfinite(actual) && std::fabs(actual - wanted) <= 0.001f,
					      where + " distance: expected " + std::to_string(wanted) + ", got " + std::to_string(actual));
				} else {
					Check(distance == NoDistance, where + " missing-hit distance was written");
				}
			}
		}
		if (swapped) Check(changed != 0, "swapping the two TLAS bindings did not change any query result");
	};
	verify(false);
	WriteEntry(bytes, 0, HeaderA, tlases[1].address, 1);
	WriteEntry(bytes, 1, HeaderB, tlases[0].address, 1);
	auto second = commands[1];
	Checked(second.begin(begin), "second command buffer begin");
	vk::MemoryBarrier host_barrier;
	host_barrier.srcAccessMask = vk::AccessFlagBits::eHostWrite;
	host_barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
	second.pipelineBarrier(vk::PipelineStageFlagBits::eHost, vk::PipelineStageFlagBits::eComputeShader, {}, 1, &host_barrier, 0,
	                       nullptr, 0, nullptr);
	second.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	second.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline.pipeline_layout, 0, 1, &set, 0, nullptr);
	second.dispatch(1, 1, 1);
	second.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eHost, {}, 1, &barrier, 0,
	                       nullptr, 0, nullptr);
	Checked(second.end(), "second command buffer end");
	submit.pCommandBuffers = &second;
	Checked(gpu.queue.submit(1, &submit, nullptr), "second submission");
	Checked(gpu.queue.waitIdle(), "second queue wait");
	verify(true);

	gpu.device.destroyPipeline(pipeline.pipeline);
	gpu.device.destroyShaderModule(module);
	gpu.device.destroyPipelineLayout(pipeline.pipeline_layout);
	gpu.device.destroyDescriptorPool(descriptor_pool);
	gpu.device.destroyDescriptorSetLayout(pipeline.descriptor_set_layout);
	gpu.device.destroyCommandPool(command_pool);
	DestroyBuffer(gpu, data);
	DestroyBuffer(gpu, table);
	for (auto& each: tlases) DestroyStructure(gpu, each);
	for (auto& each: instance_buffers) DestroyBuffer(gpu, each);
	DestroyStructure(gpu, blas);
	DestroyBuffer(gpu, vertex_buffer);
}

}

extern "C" int RunKytyRtContextPickTest() {
	const char* why = nullptr;
	auto        gpu = OpenGpu(why);
	if (!gpu) return NoDevice(why);
	Run(*gpu);
	gpu->device.destroy();
	gpu->instance.destroy();
	if (g_failures != 0) {
		std::fprintf(stderr, "%s: %u failures\n", Name, g_failures);
		return 1;
	}
	std::printf("%s: ok\n", Name);
	return 0;
}
