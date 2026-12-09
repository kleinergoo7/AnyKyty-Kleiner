#include "prx/libSceAgcDriver/KytyShim/src/Runtime.hpp"
#include "TestVulkanDevice.h"

#include "common/assert.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/pipeline/binaryCaptureGate.h"
#include "graphics/host_gpu/renderer/pipeline/manifestStartup.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineShaderDiagnostics.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/window.h"

#include <spirv-tools/libspirv.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace fs = std::filesystem;

constexpr const char* Name       = "kyty_shim_compute_pipeline_binaries";
constexpr uint32_t    BigSteps   = 10'500;
constexpr uint32_t    SmallSteps = 64;
constexpr uint32_t    Constants  = 61;
constexpr size_t      HeaderSize = 84;
constexpr size_t      KeySize    = 36;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "FAILED: %s\n", what.c_str());
	g_failures++;
}

void Require(bool condition, const std::string& what) {
	if (!condition) throw std::runtime_error(what);
}

uint32_t Constant(uint32_t step) {
	return (0x9e3779b9u * (step % Constants + 1u)) | 1u;
}

uint32_t Expected(uint32_t seed, uint32_t steps) {
	uint32_t value = seed;
	for (uint32_t step = 0; step < steps; step++) {
		const auto k = Constant(step);
		switch (step % 3u) {
			case 0: value *= k; break;
			case 1: value += k; break;
			default: value ^= k; break;
		}
	}
	return value;
}

std::vector<uint32_t> ChainShader(uint32_t steps) {
	std::string text = R"(
               OpCapability Shader
               OpCapability PhysicalStorageBufferAddresses
               OpExtension "SPV_KHR_physical_storage_buffer"
               OpMemoryModel PhysicalStorageBuffer64 GLSL450
               OpEntryPoint GLCompute %main "main" %push
               OpExecutionMode %main LocalSize 1 1 1
               OpDecorate %Push Block
               OpMemberDecorate %Push 0 Offset 0
               OpMemberDecorate %Push 1 Offset 8
               OpDecorate %Out Block
               OpMemberDecorate %Out 0 Offset 0
       %void = OpTypeVoid
         %fn = OpTypeFunction %void
       %uint = OpTypeInt 32 0
        %int = OpTypeInt 32 1
        %Out = OpTypeStruct %uint
     %outptr = OpTypePointer PhysicalStorageBuffer %Out
       %Push = OpTypeStruct %outptr %uint
    %pushptr = OpTypePointer PushConstant %Push
       %push = OpVariable %pushptr PushConstant
   %push_out = OpTypePointer PushConstant %outptr
  %push_uint = OpTypePointer PushConstant %uint
   %out_uint = OpTypePointer PhysicalStorageBuffer %uint
       %int0 = OpConstant %int 0
       %int1 = OpConstant %int 1
)";
	for (uint32_t i = 0; i < Constants; i++) {
		text += "%k" + std::to_string(i) + " = OpConstant %uint " + std::to_string(Constant(i)) + "\n";
	}
	text += R"(
       %main = OpFunction %void None %fn
      %entry = OpLabel
       %pout = OpAccessChain %push_out %push %int0
        %out = OpLoad %outptr %pout
      %pseed = OpAccessChain %push_uint %push %int1
         %v0 = OpLoad %uint %pseed
)";
	static constexpr const char* Ops[] = {"OpIMul", "OpIAdd", "OpBitwiseXor"};
	for (uint32_t step = 0; step < steps; step++) {
		text += "%v" + std::to_string(step + 1) + " = " + Ops[step % 3u] + " %uint %v" + std::to_string(step) + " %k" +
		        std::to_string(step % Constants) + "\n";
	}
	text += "%dst = OpAccessChain %out_uint %out %int0\nOpStore %dst %v" + std::to_string(steps) +
	        " Aligned 4\nOpReturn\nOpFunctionEnd\n";
	spvtools::SpirvTools  tools(SPV_ENV_VULKAN_1_3);
	std::vector<uint32_t> spirv;
	Require(tools.Assemble(text, &spirv), "the compute chain does not assemble");
	Require(tools.Validate(spirv), "the compute chain is not valid SPIR-V");
	return spirv;
}

void MakeModule(GraphicContext& graphics, ShaderModule& module, const std::vector<uint32_t>& code, uint64_t id) {
	module.info.stage  = ShaderType::Compute;
	module.spirv_words = static_cast<uint32_t>(code.size());
	module.id          = id;
	const vk::ShaderModuleCreateInfo info {.codeSize = code.size() * sizeof(uint32_t), .pCode = code.data()};
	Require(graphics.device.createShaderModule(&info, nullptr, &module.module) == vk::Result::eSuccess,
	        "could not create the shader module");
}

void Destroy(GraphicContext& graphics, PipelineCache::Pipeline& pipeline) {
	graphics.device.destroyPipeline(pipeline.pipeline, nullptr);
	graphics.device.destroyPipelineLayout(pipeline.pipeline_layout, nullptr);
	graphics.device.destroyDescriptorSetLayout(pipeline.descriptor_set_layout, nullptr);
	pipeline = {};
}

struct Dispatcher {
	GraphicContext&   graphics;
	vk::Buffer        buffer;
	vk::DeviceMemory  memory;
	void*             mapped  = nullptr;
	vk::DeviceAddress address = 0;
	vk::CommandPool   pool;
	vk::CommandBuffer command;
	vk::Fence         fence;
	vk::Queue         queue;

	explicit Dispatcher(GraphicContext& context): graphics(context) {
		const auto device = graphics.device;
		const vk::BufferCreateInfo buffer_info {
		    .size  = 64,
		    .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress};
		Require(device.createBuffer(&buffer_info, nullptr, &buffer) == vk::Result::eSuccess, "createBuffer failed");
		const auto requirements = device.getBufferMemoryRequirements(buffer);
		const auto& types       = graphics.physical_device_memory_properties;
		const auto  wanted = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
		uint32_t    type   = UINT32_MAX;
		for (uint32_t i = 0; i < types.memoryTypeCount && type == UINT32_MAX; i++) {
			if ((requirements.memoryTypeBits & (1u << i)) && (types.memoryTypes[i].propertyFlags & wanted) == wanted) {
				type = i;
			}
		}
		Require(type != UINT32_MAX, "no host-visible coherent memory type");
		const vk::MemoryAllocateFlagsInfo flags {.flags = vk::MemoryAllocateFlagBits::eDeviceAddress};
		const vk::MemoryAllocateInfo      allocate {
		         .pNext = &flags, .allocationSize = requirements.size, .memoryTypeIndex = type};
		Require(device.allocateMemory(&allocate, nullptr, &memory) == vk::Result::eSuccess, "allocateMemory failed");
		Require(device.bindBufferMemory(buffer, memory, 0) == vk::Result::eSuccess, "bindBufferMemory failed");
		Require(device.mapMemory(memory, 0, VK_WHOLE_SIZE, {}, &mapped) == vk::Result::eSuccess, "mapMemory failed");
		const vk::BufferDeviceAddressInfo address_info {.buffer = buffer};
		address = device.getBufferAddress(&address_info);
		const vk::CommandPoolCreateInfo pool_info {.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
		                                           .queueFamilyIndex = graphics.queue_family};
		Require(device.createCommandPool(&pool_info, nullptr, &pool) == vk::Result::eSuccess,
		        "createCommandPool failed");
		const vk::CommandBufferAllocateInfo command_info {
		    .commandPool = pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1};
		Require(device.allocateCommandBuffers(&command_info, &command) == vk::Result::eSuccess,
		        "allocateCommandBuffers failed");
		const vk::FenceCreateInfo fence_info {};
		Require(device.createFence(&fence_info, nullptr, &fence) == vk::Result::eSuccess, "createFence failed");
		device.getQueue(graphics.queue_family, 0, &queue);
	}

	~Dispatcher() {
		const auto device = graphics.device;
		device.destroyFence(fence, nullptr);
		device.destroyCommandPool(pool, nullptr);
		device.destroyBuffer(buffer, nullptr);
		device.freeMemory(memory, nullptr);
	}

	Dispatcher(const Dispatcher&)            = delete;
	Dispatcher& operator=(const Dispatcher&) = delete;

	uint32_t Run(const PipelineCache::Pipeline& pipeline, uint32_t seed) {
		struct Push {
			uint64_t address;
			uint32_t seed;
			uint32_t pad;
		} push {address, seed, 0};
		*static_cast<volatile uint32_t*>(mapped) = 0;
		const auto device = graphics.device;
		Require(device.resetFences(1, &fence) == vk::Result::eSuccess, "resetFences failed");
		Require(command.reset({}) == vk::Result::eSuccess, "command buffer reset failed");
		const vk::CommandBufferBeginInfo begin {.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit};
		Require(command.begin(&begin) == vk::Result::eSuccess, "command buffer begin failed");
		command.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
		command.pushConstants(pipeline.pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
		command.dispatch(1, 1, 1);
		Require(command.end() == vk::Result::eSuccess, "command buffer end failed");
		const vk::SubmitInfo submit {.commandBufferCount = 1, .pCommandBuffers = &command};
		Require(queue.submit(1, &submit, fence) == vk::Result::eSuccess, "queue submit failed");
		Require(device.waitForFences(1, &fence, VK_TRUE, 10'000'000'000ull) == vk::Result::eSuccess,
		        "the dispatch did not finish");
		return *static_cast<volatile uint32_t*>(mapped);
	}
};

struct Files {
	size_t binaries  = 0;
	size_t temporary = 0;
	fs::path last;
};

Files ListFiles(const fs::path& directory) {
	Files           files;
	std::error_code error;
	for (fs::directory_iterator entry(directory, error), end; !error && entry != end; entry.increment(error)) {
		const auto extension = entry->path().extension();
		if (extension == ".bin") {
			files.binaries++;
			files.last = entry->path();
		} else if (extension == ".tmp") {
			files.temporary++;
		}
	}
	return files;
}

std::vector<char> ReadFile(const fs::path& path) {
	std::ifstream file(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void WriteFile(const fs::path& path, const std::vector<char>& bytes) {
	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
	Require(static_cast<bool>(file), "could not rewrite the binary file");
}

double Milliseconds(std::chrono::steady_clock::duration elapsed) {
	return std::chrono::duration<double, std::milli>(elapsed).count();
}

bool Restore(GraphicContext& graphics, PipelineCache::Pipeline& pipeline, const ShaderModule& module) {
	return FindComputePipeline(graphics, pipeline, module, nullptr);
}

vk::Result Create(GraphicContext& graphics, PipelineCache::Pipeline& pipeline, const ShaderModule& module,
                  ComputePipelineCacheMode mode) {
	return CreateComputePipeline(graphics, pipeline, module, nullptr, mode);
}

struct ApplicationCacheCreateProbe {
	inline static ApplicationCacheCreateProbe* active = nullptr;
	PFN_vkCreateComputePipelines               previous = VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateComputePipelines;
	vk::PipelineCache                          expected;
	uint32_t                                   calls = 0;
	bool                                       direct = true;

	explicit ApplicationCacheCreateProbe(vk::PipelineCache cache): expected(cache) {
		active = this;
		VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateComputePipelines = Observe;
	}
	~ApplicationCacheCreateProbe() {
		VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateComputePipelines = previous;
		active = nullptr;
	}

	static VKAPI_ATTR VkResult VKAPI_CALL Observe(VkDevice device, VkPipelineCache cache, uint32_t count,
	                                             const VkComputePipelineCreateInfo* infos,
	                                             const VkAllocationCallbacks* allocator, VkPipeline* pipelines) {
		auto& probe = *active;
		probe.calls += count;
		probe.direct &= cache == static_cast<VkPipelineCache>(probe.expected);
		for (uint32_t i = 0; i < count; ++i) {
			VkPipelineCreateFlags2KHR flags = infos[i].flags;
			for (auto* next = static_cast<const VkBaseInStructure*>(infos[i].pNext); next; next = next->pNext) {
				if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR) {
					flags = reinterpret_cast<const VkPipelineCreateFlags2CreateInfoKHR*>(next)->flags;
				}
				probe.direct &= next->sType != VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR;
			}
			probe.direct &= (flags & (VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_KHR |
			                          VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR)) == 0;
		}
		return probe.previous(device, cache, count, infos, allocator, pipelines);
	}
};

void RebuildApplicationCache(GraphicContext& graphics, Dispatcher& dispatcher, const ShaderModule& module,
                             const fs::path& existing_binary) {
	const auto saved_binary = ReadFile(existing_binary);
	const auto saved_time = fs::last_write_time(existing_binary);
	const vk::PipelineCacheCreateInfo empty {};
	vk::PipelineCache application_cache;
	Require(graphics.device.createPipelineCache(&empty, nullptr, &application_cache) == vk::Result::eSuccess,
	        "could not create the application pipeline cache");

	graphics.precache_rebuild_vulkan = true;
	PipelineCache::Pipeline pipeline;
	{
		ApplicationCacheCreateProbe probe(application_cache);
		Check(!FindComputePipeline(graphics, pipeline, module, application_cache),
		      "rebuild mode accepted a lookup while a compute sidecar was present");
		Destroy(graphics, pipeline);
		Check(probe.calls == 0, "rebuild mode probed Vulkan instead of taking the application-cache fill path");
		Require(CreateComputePipeline(graphics, pipeline, module, application_cache, ComputePipelineCacheMode::Full) ==
		            vk::Result::eSuccess,
		        "the large pipeline did not build into the application cache");
		Check(probe.calls == 1 && probe.direct, "the rebuild did not issue exactly one direct application-cache create");
	}
	Check(dispatcher.Run(pipeline, 43u) == Expected(43u, BigSteps), "the rebuilt pipeline computes a wrong value");
	Destroy(graphics, pipeline);
	graphics.precache_rebuild_vulkan = false;
	Check(ReadFile(existing_binary) == saved_binary && fs::last_write_time(existing_binary) == saved_time,
	      "the application-cache rebuild rewrote the compute sidecar");

	if (graphics.pipeline_cache_lookup_enabled && graphics.pipeline_binary_internal_cache_disabled) {
		size_t size = 0;
		Require(graphics.device.getPipelineCacheData(application_cache, &size, nullptr) == vk::Result::eSuccess && size != 0,
		        "could not size the rebuilt application cache");
		std::vector<uint8_t> data(size);
		Require(graphics.device.getPipelineCacheData(application_cache, &size, data.data()) == vk::Result::eSuccess,
		        "could not serialize the rebuilt application cache");
		vk::PipelineCache restored;
		const vk::PipelineCacheCreateInfo populated {.initialDataSize = size, .pInitialData = data.data()};
		Require(graphics.device.createPipelineCache(&populated, nullptr, &restored) == vk::Result::eSuccess,
		        "could not reload the rebuilt application cache");
		graphics.compute_pipeline_binaries = false;
		Check(FindComputePipeline(graphics, pipeline, module, restored),
		      "the serialized application cache could not restore the exact compute pipeline without compilation");
		Destroy(graphics, pipeline);
		graphics.compute_pipeline_binaries = true;
		graphics.device.destroyPipelineCache(restored, nullptr);
	}
	graphics.device.destroyPipelineCache(application_cache, nullptr);
}

void RefusedFile(GraphicContext& graphics, Dispatcher& dispatcher, const ShaderModule& module, const fs::path& path,
                 const std::vector<char>& bytes, const std::string& what, uint32_t seed) {
	WriteFile(path, bytes);
	if (what != "corrupted") Check(!ComputePipelineOnDisk(graphics, module), "a " + what + " file was found on disk");
	PipelineCache::Pipeline pipeline;
	Check(!Restore(graphics, pipeline, module), "a " + what + " file was restored");
	Check(!pipeline.pipeline, "a refused " + what + " file left a pipeline behind");
	Destroy(graphics, pipeline);
	Check(Create(graphics, pipeline, module, ComputePipelineCacheMode::Full) == vk::Result::eSuccess,
	      "the pipeline was not compiled again after a " + what + " file");
	Check(dispatcher.Run(pipeline, seed) == Expected(seed, BigSteps), "the pipeline compiled after a " + what +
	                                                                        " file computes a wrong value");
	Destroy(graphics, pipeline);
	Check(Restore(graphics, pipeline, module), "the file written again after a " + what + " file is not restored");
	Destroy(graphics, pipeline);
}

void SeedCompileCase(GraphicContext& graphics, Dispatcher& dispatcher, const ShaderModule& module,
                     const fs::path& normal, const fs::path& seed, const std::vector<char>& bytes,
                     const std::string& what, uint32_t expected_seed) {
	WriteFile(seed, bytes);
	std::error_code error;
	fs::remove(normal, error);
	const auto compiles_before = GetDriverCompileCounts().compute;
	PipelineCache::Pipeline pipeline;
	Check(!Restore(graphics, pipeline, module), "a " + what + " seed was restored");
	Check(!pipeline.pipeline, "a refused " + what + " seed left a pipeline behind");
	Destroy(graphics, pipeline);
	Check(Create(graphics, pipeline, module, ComputePipelineCacheMode::Full) == vk::Result::eSuccess,
	      "the pipeline was not compiled after a " + what + " seed");
	Check(GetDriverCompileCounts().compute > compiles_before,
	      "a " + what + " seed did not count its fallback driver compile");
	Check(dispatcher.Run(pipeline, expected_seed) == Expected(expected_seed, BigSteps),
	      "the pipeline compiled after a " + what + " seed computes a wrong value");
	Destroy(graphics, pipeline);
}

int RunSeed(GraphicContext& graphics, const fs::path& seed_directory) {
	const auto normal_directory = fs::temp_directory_path() /
	                              ("kyty-compute-binaries-seed-normal-" +
	                               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	std::error_code error;
	fs::remove_all(normal_directory, error);
	graphics.compute_pipeline_binary_directory = normal_directory;
	const auto code = ChainShader(BigSteps);
	ShaderModule module;
	MakeModule(graphics, module, code, 0x5200);
	Dispatcher dispatcher(graphics);
	PipelineCache::Pipeline pipeline;
	Check(Create(graphics, pipeline, module, ComputePipelineCacheMode::Full) == vk::Result::eSuccess,
	      "the seed fixture pipeline was not created");
	Check(dispatcher.Run(pipeline, 37u) == Expected(37u, BigSteps), "the seed fixture pipeline computes a wrong value");
	Destroy(graphics, pipeline);
	const auto files = ListFiles(normal_directory);
	Require(files.binaries == 1, "the seed fixture did not write exactly one binary");
	const auto normal = files.last;
	const auto valid  = ReadFile(normal);
	Require(valid.size() > HeaderSize, "the seed fixture binary is too small");
	const auto seed = seed_directory / normal.filename();

	// Normal cache wins: a valid normal file restores even when the seed copy is corrupt.
	WriteFile(seed, valid);
	auto corrupt_seed = valid;
	corrupt_seed.back() = static_cast<char>(corrupt_seed.back() ^ 0x5a);
	WriteFile(seed, corrupt_seed);
	const auto compiles_before = GetDriverCompileCounts().compute;
	Check(Restore(graphics, pipeline, module), "a valid normal binary did not win over a corrupt seed");
	Check(GetDriverCompileCounts().compute == compiles_before, "a normal restore counted a driver compile");
	Destroy(graphics, pipeline);
	Check(ReadFile(seed) == corrupt_seed, "a normal restore modified the seed");

	// A missing normal file is served from a valid seed, read-only.
	fs::remove(normal, error);
	WriteFile(seed, valid);
	const auto before_seed_restore = fs::last_write_time(seed);
	Check(Restore(graphics, pipeline, module), "a valid seed did not restore a missing normal binary");
	Check(GetDriverCompileCounts().compute == compiles_before, "a seed restore counted a driver compile");
	Check(fs::last_write_time(seed) == before_seed_restore, "a seed restore modified the seed file");
	Destroy(graphics, pipeline);

	// Device mismatch is refused, then the foreground compiles instead.
	auto bad_device = valid;
	bad_device[12] = static_cast<char>(bad_device[12] ^ 0x01);
	SeedCompileCase(graphics, dispatcher, module, normal, seed, bad_device, "foreign-device", 41u);
	// Pipeline key mismatch is refused.
	auto bad_pipeline = valid;
	bad_pipeline[48] = static_cast<char>(bad_pipeline[48] ^ 0x01);
	SeedCompileCase(graphics, dispatcher, module, normal, seed, bad_pipeline, "foreign-pipeline", 43u);
	// Corrupt payload checksum is refused.
	auto bad_checksum = valid;
	bad_checksum.back() = static_cast<char>(bad_checksum.back() ^ 0x5a);
	SeedCompileCase(graphics, dispatcher, module, normal, seed, bad_checksum, "checksum", 47u);
	// Corrupt normal file is authoritative: the seed is not used as a fallback.
	WriteFile(normal, bad_checksum);
	WriteFile(seed, valid);
	const auto corrupt_normal_before = GetDriverCompileCounts().compute;
	Check(!Restore(graphics, pipeline, module), "a corrupt normal binary was replaced by a seed");
	Check(!pipeline.pipeline, "a corrupt normal binary left a pipeline behind");
	Destroy(graphics, pipeline);
	Check(Create(graphics, pipeline, module, ComputePipelineCacheMode::Full) == vk::Result::eSuccess,
	      "the pipeline was not compiled after a corrupt normal binary");
	Check(GetDriverCompileCounts().compute > corrupt_normal_before,
	      "a corrupt normal binary did not count its fallback driver compile");
	Check(dispatcher.Run(pipeline, 53u) == Expected(53u, BigSteps),
	      "the pipeline compiled after a corrupt normal binary computes a wrong value");
	Destroy(graphics, pipeline);
	Check(ReadFile(seed) == valid, "a corrupt normal compile modified the seed");

	fs::remove_all(normal_directory, error);
	fs::remove_all(seed_directory, error);
	graphics.device.destroyShaderModule(module.module, nullptr);
	if (g_failures == 0) std::printf("%s: ok (binary seed contracts)\n", Name);
	return g_failures != 0 ? 1 : 0;
}

int RunFallbackOnly(GraphicContext& graphics, Dispatcher& dispatcher, const ShaderModule& big, const fs::path& directory) {
	PipelineCache::Pipeline pipeline;
	Check(!Restore(graphics, pipeline, big), "a lookup without binaries or a Vulkan pipeline cache succeeded");
	Check(!ComputePipelineOnDisk(graphics, big), "a binary was found on disk without the extensions");
	Destroy(graphics, pipeline);
	Check(Create(graphics, pipeline, big, ComputePipelineCacheMode::Full) == vk::Result::eSuccess,
	      "the large pipeline was not created without binaries");
	Check(dispatcher.Run(pipeline, 7u) == Expected(7u, BigSteps), "the large pipeline computes a wrong value");
	Destroy(graphics, pipeline);
	Check(ListFiles(directory).binaries == 0, "a binary file was written without the extensions");
	if (g_failures != 0) return 1;
	std::printf("%s: ok (compute pipeline binaries unavailable on %s: fallback path only)\n", Name,
	            graphics.physical_device_properties.deviceName.data());
	return 0;
}

void TestTranslationOptionCacheKey() {
	Check(ShaderTranslationOptionsHash("", "", "", "") == 0, "an unguarded run has no translation-option key");
	const auto guarded = ShaderTranslationOptionsHash("16384", "", "", "");
	const auto other   = ShaderTranslationOptionsHash("240", "", "", "");
	const auto debug   = ShaderTranslationOptionsHash("", "4096", "", "");
	Check(guarded != 0 && other != 0 && debug != 0, "a guard option produces a translation-option key");
	Check(guarded != other, "two guard limits do not share a cache fingerprint");
	Check(guarded != debug, "the pixel and compute guard options are distinct keys");
	Check(ShaderTranslationOptionsSuffix(0).empty(), "no suffix is added for an unguarded run");
	const auto suffix = ShaderTranslationOptionsSuffix(guarded);
	Check(suffix.starts_with("-t") && suffix.size() == 18,
	      "the guard suffix is a stable, path-safe token: " + suffix);
	Check(suffix != ShaderTranslationOptionsSuffix(other), "different guard limits get different store paths");
	Check(ShaderTranslationOptionsHash("16384", "", "", "") == guarded,
	      "the translation-option key is deterministic");
#if !defined(_WIN32)
	// The runtime key must follow the same environment the recompiler reads.
	const char* saved = std::getenv("KYTY_GUARD_PIXEL_LOOPS");
	const std::string kept = saved != nullptr ? saved : "";
	setenv("KYTY_GUARD_PIXEL_LOOPS", "16384", 1);
	Check(ShaderTranslationOptionsHash() == guarded, "the runtime key reads KYTY_GUARD_PIXEL_LOOPS");
	if (saved != nullptr) {
		setenv("KYTY_GUARD_PIXEL_LOOPS", kept.c_str(), 1);
	} else {
		unsetenv("KYTY_GUARD_PIXEL_LOOPS");
		Check(ShaderTranslationOptionsHash() == 0, "an unguarded environment has no translation-option key");
	}
#endif
}

void TestDemandQueueHelpers() {
	std::deque<int> jobs {3, 8, 5};
	const auto      wanted = NextWantedJob(jobs, [](int job) { return job == 8; });
	Check(wanted.has_value() && *wanted == 1, "a demanded job is selected ahead of earlier unrelated jobs");
	Check(!NextWantedJob(jobs, [](int job) { return job == 99; }).has_value(),
	      "no job is selected when none is demanded");

	ManifestCompileQueue<int> queue(1, 1);
	queue.Push(7);
	Check(queue.Any([](int job) { return job == 7; }), "the queue reports a matching job");
	Check(!queue.Any([](int job) { return job == 8; }), "the queue does not report a missing job");
	Check(!queue.Any([](int) { return false; }), "an empty predicate finds nothing");

	ComputeDemandLiveness demand;
	Check(ComputeDemandNext(demand) == ComputeDemandAction::CompileFallback,
	      "a pending compute job with no owner falls back to the foreground");
	Check(std::string_view(ComputeDemandFallbackReason(demand)) == "job-vanished",
	      "a vanished compute job reports its exact reason");
	demand.manifest_queued = true;
	demand.manifest_serviceable = true;
	Check(ComputeDemandNext(demand) == ComputeDemandAction::Wait, "a queued manifest job with a worker is waited for");
	demand.manifest_serviceable = false;
	Check(ComputeDemandNext(demand) == ComputeDemandAction::CompileFallback,
	      "a queued manifest job with no driver worker falls back");
	Check(std::string_view(ComputeDemandFallbackReason(demand)) == "manifest-worker-unavailable",
	      "a missing manifest worker reports its exact reason");
	demand.manifest_queued = false;
	demand.manifest_running = true;
	demand.manifest_serviceable = true;
	Check(ComputeDemandNext(demand) == ComputeDemandAction::Wait, "a running manifest job is waited for");
	demand.stopping = true;
	Check(ComputeDemandNext(demand) == ComputeDemandAction::CompileFallback, "cancellation always falls back");
	Check(std::string_view(ComputeDemandFallbackReason(demand)) == "async-stopping",
	      "cancellation reports its exact reason");
	demand = {};
	demand.async_queued = true;
	demand.async_serviceable = true;
	Check(ComputeDemandNext(demand) == ComputeDemandAction::Wait, "a queued async job with a worker is waited for");
	demand.async_serviceable = false;
	demand.manifest_queued = true;
	demand.manifest_serviceable = true;
	Check(ComputeDemandNext(demand) == ComputeDemandAction::Wait,
	      "a manifest job wins over an unserviceable async copy");
	demand = {};
	demand.async_running = true;
	demand.async_serviceable = false;
	Check(ComputeDemandNext(demand) == ComputeDemandAction::CompileFallback,
	      "an async job with no worker left falls back");
}

void TestDriverCacheSavePolicy() {
	constexpr uint64_t MiB    = 1ull << 20;
	constexpr uint64_t Stub   = 100 * 1024; // the observed 0.1 MiB on-disk file
	constexpr uint64_t Wanted = 78 * MiB;
	constexpr uint64_t Budget = 128 * MiB;
	constexpr uint64_t Hard   = 0xffff'ffffull; // driver payload limit

	const auto policy = DefaultDriverCacheSavePolicy(Budget, Hard, Hard, false);
	Check(policy.allow_growth, "the default driver-cache policy allows growth");
	Check(policy.budget == Budget && policy.hard_limit == Hard, "the default policy keeps the configured bounds");
	Check(ClassifyDriverCacheSave(Wanted, Stub, policy) == DriverCacheSaveAction::Write,
	      "a 78 MiB cache may grow a 0.1 MiB stub within the budget");
	Check(ClassifyDriverCacheSave(Wanted, 0, policy) == DriverCacheSaveAction::Write,
	      "a first save is never blocked by growth");
	Check(ClassifyDriverCacheSave(Budget + 1, Stub, policy) == DriverCacheSaveAction::SkipOversize,
	      "the save budget still bounds growth");
	Check(ClassifyDriverCacheSave(Hard + 1, Stub, policy) == DriverCacheSaveAction::SkipTooLarge,
	      "the driver payload limit is still enforced");
	Check(ClassifyDriverCacheSave(Wanted, Stub, {.budget = Budget, .hard_limit = Hard}) ==
	          DriverCacheSaveAction::SkipWouldGrow,
	      "the opt-in KEEP_WARMED policy preserves the old no-clobber behaviour");
}

void TestBinaryCaptureGate() {
	BinaryCaptureGate<1> gate;
	const fs::path       first  = "a.bin";
	const fs::path       second = "b.bin";
	const fs::path       third  = "c.bin";

	{
		auto lease_first = gate.AcquireCapture(first);
		Check(lease_first.Generation() == 0, "fresh capture generation is not 0");
		Check(!lease_first.WaitedPublished(), "uncontended capture reported waited_published");

		std::atomic<bool>     other_finished {false};
		std::atomic<uint64_t> first_generation {UINT64_MAX};
		std::atomic<uint64_t> second_generation {UINT64_MAX};
		std::thread           lookup_thread([&] {
			first_generation.store(gate.Generation(first), std::memory_order_relaxed);
			second_generation.store(gate.Generation(second), std::memory_order_relaxed);
			auto lease_second = gate.AcquireCapture(second);
			Check(lease_second.Generation() == 0, "unrelated path saw wrong initial generation");
			Check(!lease_second.WaitedPublished(), "unrelated path blocked on collided stripe");
			lease_second.Finish(true);
			other_finished.store(true, std::memory_order_release);
		});
		lookup_thread.join();
		Check(other_finished.load(std::memory_order_acquire),
		      "unrelated path in the same stripe blocked during active capture");
		Check(first_generation.load(std::memory_order_relaxed) == 0, "in-flight generation lookup changed prematurely");
		Check(second_generation.load(std::memory_order_relaxed) == 0, "unrelated path lookup returned nonzero generation");
		Check(gate.Generation(second) == 1, "published unrelated path did not advance generation");

		std::atomic<bool>     same_entered {false};
		std::atomic<bool>     same_finished {false};
		std::atomic<uint64_t> same_generation {0};
		std::atomic<bool>     same_waited_published {false};
		std::thread           same_path_thread([&] {
			same_entered.store(true, std::memory_order_release);
			auto waited_lease = gate.AcquireCapture(first);
			same_generation.store(waited_lease.Generation(), std::memory_order_relaxed);
			same_waited_published.store(waited_lease.WaitedPublished(), std::memory_order_relaxed);
			waited_lease.Finish(false);
			same_finished.store(true, std::memory_order_release);
		});
		while (!same_entered.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		Check(!same_finished.load(std::memory_order_acquire), "same path capture did not wait for active owner");
		lease_first.Finish(true);
		same_path_thread.join();
		Check(same_finished.load(std::memory_order_acquire), "same path capture did not finish after owner released");
		Check(same_waited_published.load(std::memory_order_relaxed), "same path waiter missed published update");
		Check(same_generation.load(std::memory_order_relaxed) == 1, "same path waiter saw wrong generation");
	}

	{
		auto                  lease_third = gate.AcquireCapture(third);
		std::atomic<bool>     failed_entered {false};
		std::atomic<bool>     failed_finished {false};
		std::atomic<uint64_t> failed_generation {UINT64_MAX};
		std::atomic<bool>     failed_waited_published {true};
		std::thread           failed_waiter([&] {
			failed_entered.store(true, std::memory_order_release);
			auto next_lease = gate.AcquireCapture(third);
			failed_generation.store(next_lease.Generation(), std::memory_order_relaxed);
			failed_waited_published.store(next_lease.WaitedPublished(), std::memory_order_relaxed);
			failed_finished.store(true, std::memory_order_release);
		});
		while (!failed_entered.load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		Check(!failed_finished.load(std::memory_order_acquire), "same path waiter did not block on failed capture owner");
		lease_third.Finish(false);
		failed_waiter.join();
		Check(failed_finished.load(std::memory_order_acquire), "waiter stayed blocked after failed capture");
		Check(!failed_waited_published.load(std::memory_order_relaxed),
		      "failed capture falsely reported waited_published");
		Check(failed_generation.load(std::memory_order_relaxed) == 0, "failed capture advanced generation");
		Check(gate.Generation(third) == 0, "generation changed after failed capture");
	}
}

int Run(GraphicContext& graphics) {
	TestBinaryCaptureGate();
	const auto directory = fs::temp_directory_path() / ("kyty-compute-binaries-" + std::to_string(
	                                                        std::chrono::steady_clock::now().time_since_epoch().count()));
	std::error_code error;
	fs::remove_all(directory, error);
	const bool binaries = graphics.compute_pipeline_binaries;
	graphics.compute_pipeline_binary_directory = directory;

	const auto  big_code   = ChainShader(BigSteps);
	const auto  small_code = ChainShader(SmallSteps);
	ShaderModule big;
	ShaderModule small;
	MakeModule(graphics, big, big_code, 0x5100);
	MakeModule(graphics, small, small_code, 0x5101);
	Require(big.spirv_words >= 50'000 && small.spirv_words < 50'000, "the test modules have the wrong sizes");
	int result = 0;
	{
		Dispatcher dispatcher(graphics);
		if (!binaries) {
			result = RunFallbackOnly(graphics, dispatcher, big, directory);
		} else {
			vk::StructureChain<vk::PhysicalDeviceProperties2, vk::PhysicalDevicePipelineBinaryPropertiesKHR> binary_props;
			graphics.physical_device.getProperties2(&binary_props.get<vk::PhysicalDeviceProperties2>());
			const auto& bp = binary_props.get<vk::PhysicalDevicePipelineBinaryPropertiesKHR>();
			const bool expected_disable = bp.pipelineBinaryInternalCache == VK_TRUE &&
			                              bp.pipelineBinaryInternalCacheControl == VK_TRUE &&
			                              bp.pipelineBinaryPrefersInternalCache == VK_FALSE;
			Check(graphics.pipeline_binary_internal_cache_disabled == expected_disable,
			      "pipeline_binary_internal_cache_disabled does not match physical device properties");

			PipelineCache::Pipeline pipeline;
			const auto              compiles_before = GetDriverCompileCounts().compute;
			const auto              title_before    = GetDriverCompileCounts().Foreground();
			const auto              compile_started = std::chrono::steady_clock::now();
			Check(Create(graphics, pipeline, big, ComputePipelineCacheMode::Full) == vk::Result::eSuccess,
			      "the large pipeline was not created");
			const auto compile_ms = Milliseconds(std::chrono::steady_clock::now() - compile_started);
			const auto compiles_after = GetDriverCompileCounts().compute;
			const auto title_after    = GetDriverCompileCounts().Foreground();
			Check(compiles_after > compiles_before,
			      "the driver compile counter did not record the compiled compute pipeline");
			Check(title_after > title_before,
			      "a foreground driver compile was not classified as a blocking title compile");
			Check(dispatcher.Run(pipeline, 3u) == Expected(3u, BigSteps), "the captured pipeline computes a wrong value");
			Destroy(graphics, pipeline);
			const auto files = ListFiles(directory);
			Require(files.binaries == 1 && files.temporary == 0,
			        "the capture wrote " + std::to_string(files.binaries) + " binary files and left " +
			            std::to_string(files.temporary) + " temporary files");
			const auto path      = files.last;
			const auto file_size = fs::file_size(path);
			const auto captured  = fs::last_write_time(path);
			Check(ComputePipelineOnDisk(graphics, big), "the binary of the large pipeline was not found on disk");
			Check(!ComputePipelineOnDisk(graphics, small), "a binary was found on disk for a pipeline never created");
			Check(ListFiles(directory).binaries == 1 && fs::last_write_time(path) == captured,
			      "a probe of the binaries wrote a file");

			const auto restore_started = std::chrono::steady_clock::now();
			Check(Restore(graphics, pipeline, big), "the large pipeline was not restored from its binary");
			const auto restore_ms = Milliseconds(std::chrono::steady_clock::now() - restore_started);
			Check(GetDriverCompileCounts().compute == compiles_after,
			      "a pipeline restored from its binary incremented the driver compile counter");
			Check(GetDriverCompileCounts().Foreground() == title_after,
			      "a pipeline restored from its binary was counted as a foreground compile");
			Check(dispatcher.Run(pipeline, 11u) == Expected(11u, BigSteps),
			      "the restored pipeline computes a wrong value");
			Destroy(graphics, pipeline);
			RebuildApplicationCache(graphics, dispatcher, big, path);

			const auto old_time = fs::file_time_type::clock::now() - std::chrono::hours(1);
			fs::last_write_time(path, old_time);
			const auto stored_time = fs::last_write_time(path);
			Check(Create(graphics, pipeline, big, ComputePipelineCacheMode::Full) == vk::Result::eSuccess,
			      "a full creation with a valid binary failed");
			Destroy(graphics, pipeline);
			Check(fs::last_write_time(path) == stored_time, "a full creation compiled although a valid binary exists");
			{
				PipelineCache::Pipeline cross_pipeline;
				vk::Result              cross_result = vk::Result::eErrorUnknown;
				std::thread             worker([&] {
					cross_result = Create(graphics, cross_pipeline, big, ComputePipelineCacheMode::Full);
				});
				worker.join();
				Check(cross_result == vk::Result::eSuccess, "cross-thread full creation with a valid binary failed");
				if (cross_result == vk::Result::eSuccess) {
					Check(dispatcher.Run(cross_pipeline, 19u) == Expected(19u, BigSteps),
					      "the cross-thread restored pipeline computes a wrong value");
				}
				Destroy(graphics, cross_pipeline);
				Check(fs::last_write_time(path) == stored_time,
				      "cross-thread full creation compiled although a valid binary exists");
			}
			Check(Create(graphics, pipeline, big, ComputePipelineCacheMode::KnownMiss) == vk::Result::eSuccess,
			      "a creation for a known miss failed");
			Destroy(graphics, pipeline);
			Check(fs::last_write_time(path) != stored_time, "a creation for a known miss read the binary instead of compiling");

			const auto valid = ReadFile(path);
			Require(valid.size() > HeaderSize, "the binary file written again is empty or truncated");
			Require(Restore(graphics, pipeline, big), "the binary file written again was not restored");
			Check(dispatcher.Run(pipeline, 11u) == Expected(11u, BigSteps), "the pipeline written again computes a wrong value");
			Destroy(graphics, pipeline);
			auto flipped = valid;
			flipped.back() = static_cast<char>(flipped.back() ^ 0x5a);
			RefusedFile(graphics, dispatcher, big, path, flipped, "corrupted", 13u);
			RefusedFile(graphics, dispatcher, big, path, {valid.begin(), valid.end() - 1}, "truncated", 17u);
			RefusedFile(graphics, dispatcher, big, path, {valid.begin(), valid.begin() + HeaderSize}, "header-only", 19u);
			RefusedFile(graphics, dispatcher, big, path, {}, "empty", 23u);
			auto other_key = valid;
			other_key[8 + KeySize + 4] = static_cast<char>(other_key[8 + KeySize + 4] ^ 0x01);
			RefusedFile(graphics, dispatcher, big, path, other_key, "foreign-key", 29u);
			auto bad_magic = valid;
			bad_magic[0] = 'X';
			RefusedFile(graphics, dispatcher, big, path, bad_magic, "foreign-magic", 31u);

			Check(Create(graphics, pipeline, small, ComputePipelineCacheMode::Full) == vk::Result::eSuccess,
			      "the small pipeline was not created");
			Check(!ConsumeDriverCacheWritten(), "a null driver cache reported a cache write");
			Check(dispatcher.Run(pipeline, 5u) == Expected(5u, SmallSteps), "the small pipeline computes a wrong value");
			Destroy(graphics, pipeline);
			Check(ListFiles(directory).binaries == 2, "a module below 50,000 words did not produce its own binary");
			Check(Restore(graphics, pipeline, small), "the small pipeline was not restored from its binary");
			Check(dispatcher.Run(pipeline, 31u) == Expected(31u, SmallSteps),
			      "the restored small pipeline computes a wrong value");
			Destroy(graphics, pipeline);

			graphics.compute_pipeline_binaries = false;
			Check(!ComputePipelineOnDisk(graphics, big), "a binary was found on disk while the extensions are off");
			Check(!Restore(graphics, pipeline, big), "a binary was restored while the extensions are off");
			Destroy(graphics, pipeline);
			Check(Create(graphics, pipeline, big, ComputePipelineCacheMode::Full) == vk::Result::eSuccess,
			      "the large pipeline was not created without binaries");
			Check(dispatcher.Run(pipeline, 37u) == Expected(37u, BigSteps),
			      "the pipeline created without binaries computes a wrong value");
			Destroy(graphics, pipeline);
			{
				const vk::PipelineCacheCreateInfo cache_info {};
				vk::PipelineCache                 driver_cache;
				Require(graphics.device.createPipelineCache(&cache_info, nullptr, &driver_cache) == vk::Result::eSuccess,
				        "could not create a test driver pipeline cache");
				NoteDriverCacheWritten(false);
				Check(CreateComputePipeline(graphics, pipeline, small, driver_cache, ComputePipelineCacheMode::Full) ==
				          vk::Result::eSuccess,
				      "the small pipeline did not compile into a driver cache");
				Check(ConsumeDriverCacheWritten(), "compiling into a driver cache did not mark it written");
				Check(!ConsumeDriverCacheWritten(), "consuming the driver cache write flag did not reset it");
				Destroy(graphics, pipeline);
				graphics.device.destroyPipelineCache(driver_cache, nullptr);
			}
			graphics.compute_pipeline_binaries = true;

			fs::remove(path);
			constexpr uint32_t                     Writers = 4;
			std::vector<PipelineCache::Pipeline>   created(Writers);
			std::vector<vk::Result>                results(Writers, vk::Result::eErrorUnknown);
			std::vector<std::thread>               threads;
			for (uint32_t i = 0; i < Writers; i++) {
				threads.emplace_back([&, i] {
					results[i] = Create(graphics, created[i], big, ComputePipelineCacheMode::KnownMiss);
				});
			}
			for (auto& thread: threads) thread.join();
			for (uint32_t i = 0; i < Writers; i++) {
				Check(results[i] == vk::Result::eSuccess, "a concurrent creation failed");
				Destroy(graphics, created[i]);
			}
			const auto concurrent = ListFiles(directory);
			Check(concurrent.binaries == 2 && concurrent.temporary == 0,
			      "concurrent captures left " + std::to_string(concurrent.binaries) + " binary files and " +
			          std::to_string(concurrent.temporary) + " temporary files");
			Check(Restore(graphics, pipeline, big), "the binary written by concurrent captures is not restored");
			Check(dispatcher.Run(pipeline, 41u) == Expected(41u, BigSteps),
			      "the pipeline restored after concurrent captures computes a wrong value");
			Destroy(graphics, pipeline);

			constexpr uint32_t BigStepsOther = BigSteps + 1;
			const auto         other_code    = ChainShader(BigStepsOther);
			ShaderModule       big2;
			MakeModule(graphics, big2, other_code, 0x5102);
			PipelineCache::Pipeline writer_pipeline;
			vk::Result              writer_result = vk::Result::eErrorUnknown;
			std::atomic<bool>       writer_done {false};
			std::thread             writer([&] {
				writer_result = Create(graphics, writer_pipeline, big2, ComputePipelineCacheMode::KnownMiss);
				writer_done.store(true, std::memory_order_release);
			});
			size_t lookup_iterations = 0;
			do {
				PipelineCache::Pipeline restored_big;
				const bool              restored = Restore(graphics, restored_big, big);
				Check(restored, "cached lookup failed while another compute pipeline was capturing");
				if (restored) {
					Check(dispatcher.Run(restored_big, 47u) == Expected(47u, BigSteps),
					      "cached lookup during concurrent capture computed a wrong value");
					Destroy(graphics, restored_big);
				}
				if (++lookup_iterations >= 8u) {
					std::this_thread::yield();
				}
			} while (!writer_done.load(std::memory_order_acquire) && lookup_iterations < 128u);
			writer.join();
			Check(writer_result == vk::Result::eSuccess,
			      "uncached capture failed during concurrent cached lookups");
			if (writer_result == vk::Result::eSuccess) {
				Check(dispatcher.Run(writer_pipeline, 53u) == Expected(53u, BigStepsOther),
				      "uncached pipeline captured during concurrent lookups computes a wrong value");
			}
			Destroy(graphics, writer_pipeline);
			Check(Restore(graphics, pipeline, big2),
			      "uncached pipeline captured during concurrent lookups is not restored");
			Destroy(graphics, pipeline);
			graphics.device.destroyShaderModule(big2.module, nullptr);
			const auto after_concurrent_lookup = ListFiles(directory);
			Check(after_concurrent_lookup.binaries == 3 && after_concurrent_lookup.temporary == 0,
			      "concurrent lookup during capture left " +
			          std::to_string(after_concurrent_lookup.binaries) + " binary files and " +
			          std::to_string(after_concurrent_lookup.temporary) + " temporary files");

#if defined(_WIN32)
			constexpr size_t CacheDirectoryLength = 220;
			Require(directory.native().size() + 1 < CacheDirectoryLength, "the temporary root is too long for the path test");
			const auto long_directory =
			    directory / std::string(CacheDirectoryLength - directory.native().size() - 1, 'a');
			fs::create_directories(long_directory);
			graphics.compute_pipeline_binary_directory = fs::proximate(long_directory, fs::current_path());
			Check(Create(graphics, pipeline, big, ComputePipelineCacheMode::Full) == vk::Result::eSuccess,
			      "creating a compute pipeline in the long cache directory failed");
			Destroy(graphics, pipeline);
			const auto long_files = ListFiles(long_directory);
			Check(long_files.binaries == 1 && long_files.temporary == 0,
			      "the long cache directory did not save exactly one binary with no temporary files");
			const bool restored = Restore(graphics, pipeline, big);
			Check(restored, "the compute pipeline binary in the long cache directory was not restored");
			if (restored) {
				Check(dispatcher.Run(pipeline, 43u) == Expected(43u, BigSteps),
				      "the compute pipeline restored from the long cache directory computes a wrong value");
			}
			Destroy(graphics, pipeline);
#endif

			if (g_failures == 0) {
				std::printf("%s: ok (%s, %u words, file %ju bytes, compile %.1f ms, restore %.1f ms)\n", Name,
				            graphics.physical_device_properties.deviceName.data(), big.spirv_words,
				            static_cast<uintmax_t>(file_size), compile_ms, restore_ms);
			}
			result = g_failures == 0 ? 0 : 1;
		}
	}
	graphics.device.destroyShaderModule(big.module, nullptr);
	graphics.device.destroyShaderModule(small.module, nullptr);
	fs::remove_all(directory, error);
	return result;
}

struct Device {
	GraphicContext graphics;

	~Device() {
		if (graphics.device) graphics.device.destroy(nullptr);
		if (graphics.instance) graphics.instance.destroy(nullptr);
	}
};

}

extern "C" int RunKytyComputePipelineBinariesSeedTest() {
	const auto seed_directory =
	    fs::temp_directory_path() /
	    ("kyty-compute-binaries-seed-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	std::error_code error;
	fs::remove_all(seed_directory, error);
	fs::create_directories(seed_directory, error);
	if (error) {
		std::fprintf(stderr, "FAILED: %s: could not create the binary seed directory\n", Name);
		return 1;
	}
#if defined(_WIN32)
	const auto set = _putenv_s("KYTY_PIPELINE_BINARY_SEED_DIR", seed_directory.string().c_str());
	if (set != 0) {
		std::fprintf(stderr, "FAILED: %s: could not set the binary seed directory\n", Name);
		return 1;
	}
#else
	if (setenv("KYTY_PIPELINE_BINARY_SEED_DIR", seed_directory.c_str(), 1) != 0) {
		std::fprintf(stderr, "FAILED: %s: could not set the binary seed directory\n", Name);
		return 1;
	}
#endif
	try {
		const Common::SoftExitScope soft_exit;
		KytyShim::StartRuntime();
		std::string error_text;
		{
			Device device;
			bool   created = false;
			try {
				created = CreateHeadlessVulkan(device.graphics, nullptr, error_text);
			} catch (const Common::SoftExitError& stop) {
				error_text = stop.what();
			}
			if (created) return RunSeed(device.graphics, seed_directory);
		}
		KytyShimTests::TestVulkanDevice plain;
		if (const auto* unavailable = plain.Initialize()) {
			const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
			std::fprintf(stderr, "%s: %s, no usable Vulkan device (%s; %s)\n", Name, required ? "FAILED" : "skipped",
			             error_text.c_str(), unavailable);
			return required ? 1 : 77;
		}
		std::fprintf(stderr, "%s: the emulator's device is unavailable (%s), testing the seed on a plain device\n",
		             Name, error_text.c_str());
		return RunSeed(plain.graphics, seed_directory);
	} catch (const std::exception& error) {
		std::fprintf(stderr, "FAILED: %s: %s\n", Name, error.what());
		return 1;
	}
}

extern "C" int RunKytyComputePipelineBinariesTest() {
	try {
		TestTranslationOptionCacheKey();
		TestDemandQueueHelpers();
		TestDriverCacheSavePolicy();
		if (g_failures != 0) {
			std::fprintf(stderr, "%s: %d CPU-only checks failed\n", Name, g_failures);
			return 1;
		}
		const Common::SoftExitScope soft_exit;
		KytyShim::StartRuntime();
		std::string error;
		{
			Device device;
			bool   created = false;
			try {
				created = CreateHeadlessVulkan(device.graphics, nullptr, error);
			} catch (const Common::SoftExitError& stop) {
				error = stop.what();
			}
			if (created) return Run(device.graphics);
		}
		KytyShimTests::TestVulkanDevice plain;
		if (const auto* unavailable = plain.Initialize()) {
			const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
			std::fprintf(stderr, "%s: %s, no usable Vulkan device (%s; %s)\n", Name, required ? "FAILED" : "skipped",
			             error.c_str(), unavailable);
			return required ? 1 : 77;
		}
		std::fprintf(stderr, "%s: the emulator's device is unavailable (%s), testing the fallback on a plain device\n",
		             Name, error.c_str());
		return Run(plain.graphics);
	} catch (const std::exception& error) {
		std::fprintf(stderr, "FAILED: %s: %s\n", Name, error.what());
		return 1;
	}
}
