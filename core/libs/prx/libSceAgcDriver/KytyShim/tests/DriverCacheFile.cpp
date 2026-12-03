#include "TestVulkanDevice.h"

#include "graphics/host_gpu/renderer/pipeline/driverCacheFile.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <spirv-tools/libspirv.hpp>

#include <fmt/format.h>
#include <xxhash.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace fs = std::filesystem;

constexpr const char* Name      = "kyty_shim_driver_cache_file";
constexpr uint32_t    Synthetic = 48;
constexpr uint64_t    FourGiB   = uint64_t {1} << 32u;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "FAILED: %s\n", what.c_str());
	g_failures++;
}

void Require(bool condition, const std::string& what) {
	if (!condition) throw std::runtime_error(what);
}

double Seconds(std::chrono::steady_clock::time_point started) {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
}

std::vector<uint8_t> Pattern(size_t size, uint64_t seed) {
	std::vector<uint8_t> bytes(size);
	uint64_t             state = seed * 0x9e3779b97f4a7c15ull + 1u;
	for (auto& byte: bytes) {
		state ^= state << 13u;
		state ^= state >> 7u;
		state ^= state << 17u;
		byte = static_cast<uint8_t>(state >> 32u);
	}
	return bytes;
}

bool TemporaryLeft(const fs::path& path) {
	const auto prefix = path.filename().string() + ".";
	for (const auto& entry: fs::directory_iterator(path.parent_path())) {
		const auto name = entry.path().filename().string();
		if (name.starts_with(prefix) && name.ends_with(".tmp")) return true;
	}
	return false;
}

bool Same(const DriverCacheFile::Payload& loaded, std::span<const uint8_t> wanted) {
	return loaded.size == wanted.size() && std::equal(wanted.begin(), wanted.end(), loaded.data.get());
}

void Corrupt(const fs::path& path, uint64_t offset) {
	std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
	file.seekg(static_cast<std::streamoff>(offset));
	char byte = 0;
	file.read(&byte, 1);
	byte = static_cast<char>(byte ^ 0x40);
	file.seekp(static_cast<std::streamoff>(offset));
	file.write(&byte, 1);
	Require(static_cast<bool>(file), "could not corrupt the test file");
}

void RoundTrips(const fs::path& dir) {
	const std::string signature = "KytyPC2:00000000:00000000:00000000:test\n";
	for (const size_t size: {size_t {0}, size_t {1}, size_t {4095}, size_t {(1u << 20u) + 3u}}) {
		for (const uint64_t chunk: {uint64_t {1}, uint64_t {7}, uint64_t {4096}, DriverCacheFile::ChunkBytes}) {
			if (chunk == 1 && size > 4096) continue;
			const auto payload = Pattern(size, size * 31u + chunk);
			const auto path    = dir / fmt::format("round-{}-{}.bin", size, chunk);
			const auto what    = fmt::format("{} bytes in chunks of {}", size, chunk);
			Check(DriverCacheFile::Write(path, signature, payload, chunk) == DriverCacheFile::WriteResult::Written,
			      "write " + what);
			Check(!TemporaryLeft(path), "temporary file left after " + what);
			Check(fs::file_size(path) == signature.size() + sizeof(uint64_t) + size, "file size for " + what);
			DriverCacheFile::Payload loaded;
			size_t                   allocated = 0;
			const auto               result    = DriverCacheFile::Read(
                path, signature, loaded, [&](size_t bytes) { allocated = bytes; }, chunk);
			const auto expected_hash = XXH3_64bits(payload.data(), payload.size());
			Check(result == DriverCacheFile::ReadResult::Loaded, "read " + what);
			Check(Same(loaded, payload), "payload of " + what);
			Check(loaded.hash == expected_hash, "hash of " + what);
			Check(allocated == size, "allocation report for " + what);
			const auto hashed_path = dir / fmt::format("prehashed-{}-{}.bin", size, chunk);
			Check(DriverCacheFile::Write(hashed_path, signature, payload, chunk, expected_hash) ==
			          DriverCacheFile::WriteResult::Written,
			      "write prehashed " + what);
			DriverCacheFile::Payload prehashed;
			Check(DriverCacheFile::Read(hashed_path, signature, prehashed, {}, chunk) ==
			              DriverCacheFile::ReadResult::Loaded &&
			          prehashed.hash == expected_hash && Same(prehashed, payload),
			      "prehashed round trip of " + what);
		}
	}
}

void Rejections(const fs::path& dir) {
	const std::string signature = "KytyPC2:00000000:00000000:00000000:test\n";
	const auto        payload   = Pattern(10'000, 5);
	const auto        good      = dir / "reject.bin";
	Require(DriverCacheFile::Write(good, signature, payload) == DriverCacheFile::WriteResult::Written,
	        "could not write the rejection fixture");
	const auto expect = [&](const fs::path& path, std::string_view wanted_signature, DriverCacheFile::ReadResult wanted,
	                        const std::string& what, bool allocates) {
		DriverCacheFile::Payload loaded {.data = std::make_unique<uint8_t[]>(3), .size = 3};
		bool                     allocated = false;
		Check(DriverCacheFile::Read(path, wanted_signature, loaded, [&](size_t) { allocated = true; }) == wanted, what);
		Check(loaded.size == 0 && loaded.data == nullptr, what + " leaves no payload");
		Check(allocated == allocates, what + (allocates ? " reads the payload" : " is refused before allocating"));
	};
	auto other_signature = signature;
	other_signature[9] = '1';
	expect(good, other_signature, DriverCacheFile::ReadResult::Mismatch, "another signature", false);
	expect(good, signature + "x", DriverCacheFile::ReadResult::Mismatch, "a longer signature", false);
	const auto flipped = dir / "flipped.bin";
	fs::copy_file(good, flipped, fs::copy_options::overwrite_existing);
	Corrupt(flipped, fs::file_size(flipped) - 1);
	expect(flipped, signature, DriverCacheFile::ReadResult::Mismatch, "a changed payload byte", true);
	const auto hashed = dir / "hashed.bin";
	fs::copy_file(good, hashed, fs::copy_options::overwrite_existing);
	Corrupt(hashed, signature.size());
	expect(hashed, signature, DriverCacheFile::ReadResult::Mismatch, "a changed payload hash", true);
	const auto cut = dir / "cut.bin";
	fs::copy_file(good, cut, fs::copy_options::overwrite_existing);
	fs::resize_file(cut, fs::file_size(cut) - 1);
	expect(cut, signature, DriverCacheFile::ReadResult::Mismatch, "a truncated payload", true);
	fs::resize_file(cut, signature.size() + 3);
	expect(cut, signature, DriverCacheFile::ReadResult::InvalidSize, "a file shorter than its header", false);
	expect(dir / "missing.bin", signature, DriverCacheFile::ReadResult::InvalidSize, "a missing file", false);
	const auto blocked = dir / "blocked.bin";
	fs::create_directories(blocked / "inside");
	Check(DriverCacheFile::Write(blocked, signature, payload) == DriverCacheFile::WriteResult::Failed,
	      "a write over a directory fails");
	Check(!TemporaryLeft(blocked), "a failed write removes its temporary file");
	Check(fs::is_directory(blocked / "inside"), "a failed write leaves the target alone");
	const auto huge = dir / "huge.bin";
	Check(DriverCacheFile::Write(huge, signature, std::span<const uint8_t>(payload.data(), uint64_t {1} << 60u)) ==
	          DriverCacheFile::WriteResult::NoSpace,
	      "a payload larger than the free space is refused");
	Check(!fs::exists(huge) && !TemporaryLeft(huge), "a refused write creates no file");
	DriverCacheFile::Payload loaded;
	Check(DriverCacheFile::Read(good, signature, loaded) == DriverCacheFile::ReadResult::Loaded && Same(loaded, payload),
	      "the original file still loads");
}

struct FreeDeleter {
	void operator()(uint8_t* data) const { std::free(data); }
};

void LargeRoundTrip(const fs::path& dir) {
	const std::string signature = "KytyPC2:00000000:00000000:00000000:large\n";
	const uint64_t    size      = FourGiB + FourGiB / 8u + 12'345u;
	const auto        path      = dir / "large.bin";
	const uint64_t    marks[]   = {0,
	                               DriverCacheFile::ChunkBytes - 8u,
	                               DriverCacheFile::ChunkBytes,
	                               FourGiB - 12u,
	                               FourGiB - 4u,
	                               FourGiB + 4u,
	                               size - 8u};
	const auto        mark      = [](uint64_t offset) { return (offset + 1u) * 0x9e3779b97f4a7c15ull; };
	{
		std::unique_ptr<uint8_t, FreeDeleter> payload(static_cast<uint8_t*>(std::calloc(size, 1)));
		Require(payload != nullptr, "could not reserve a payload over 4 GiB");
		for (const auto offset: marks) {
			const auto word = mark(offset);
			std::memcpy(payload.get() + offset, &word, sizeof(word));
		}
		const auto started = std::chrono::steady_clock::now();
		Check(DriverCacheFile::Write(path, signature, std::span<const uint8_t>(payload.get(), size)) ==
		          DriverCacheFile::WriteResult::Written,
		      "write a payload over 4 GiB");
		std::fprintf(stderr, "%s: wrote %llu bytes in %.1f s\n", Name, static_cast<unsigned long long>(size),
		             Seconds(started));
	}
	Check(fs::file_size(path) == signature.size() + sizeof(uint64_t) + size, "file size over 4 GiB");
	DriverCacheFile::Payload loaded;
	const auto               started = std::chrono::steady_clock::now();
	Check(DriverCacheFile::Read(path, signature, loaded) == DriverCacheFile::ReadResult::Loaded,
	      "read a payload over 4 GiB");
	std::fprintf(stderr, "%s: read %zu bytes in %.1f s\n", Name, loaded.size, Seconds(started));
	Check(loaded.size == size, "loaded size over 4 GiB");
	if (loaded.size == size) {
		for (const auto offset: marks) {
			uint64_t word = 0;
			std::memcpy(&word, loaded.data.get() + offset, sizeof(word));
			Check(word == mark(offset), fmt::format("word at offset {} after a round trip over 4 GiB", offset));
		}
	}
	fs::remove(path);
}

std::string DeviceSignature(const vk::PhysicalDeviceProperties& properties) {
	std::string uuid;
	for (const auto byte: properties.pipelineCacheUUID) uuid += fmt::format("{:02x}", byte);
	return fmt::format("KytyPC2:{:08x}:{:08x}:{:08x}:{}\n", properties.vendorID, properties.deviceID,
	                   properties.driverVersion, uuid);
}

std::vector<uint32_t> SyntheticShader(uint32_t index) {
	const auto text = fmt::format(R"(
               OpCapability Shader
               OpCapability PhysicalStorageBufferAddresses
               OpExtension "SPV_KHR_physical_storage_buffer"
               OpMemoryModel PhysicalStorageBuffer64 GLSL450
               OpEntryPoint GLCompute %main "main" %push
               OpExecutionMode %main LocalSize 1 1 1
               OpDecorate %Push Block
               OpMemberDecorate %Push 0 Offset 0
               OpDecorate %Out Block
               OpMemberDecorate %Out 0 Offset 0
       %void = OpTypeVoid
         %fn = OpTypeFunction %void
       %uint = OpTypeInt 32 0
        %int = OpTypeInt 32 1
        %Out = OpTypeStruct %uint
     %outptr = OpTypePointer PhysicalStorageBuffer %Out
       %Push = OpTypeStruct %outptr
    %pushptr = OpTypePointer PushConstant %Push
       %push = OpVariable %pushptr PushConstant
   %push_out = OpTypePointer PushConstant %outptr
   %out_uint = OpTypePointer PhysicalStorageBuffer %uint
       %int0 = OpConstant %int 0
      %value = OpConstant %uint {}
       %main = OpFunction %void None %fn
      %entry = OpLabel
       %pout = OpAccessChain %push_out %push %int0
        %out = OpLoad %outptr %pout
        %dst = OpAccessChain %out_uint %out %int0
               OpStore %dst %value Aligned 4
               OpReturn
               OpFunctionEnd
)",
	                              0x5eed0000u + index * 0x10001u);
	spvtools::SpirvTools  tools(SPV_ENV_VULKAN_1_3);
	std::vector<uint32_t> spirv;
	Require(tools.Assemble(text, &spirv), "the synthetic shader does not assemble");
	Require(tools.Validate(spirv), "the synthetic shader is not valid SPIR-V");
	return spirv;
}

struct Synthetics {
	vk::Device                  device;
	vk::PipelineLayout          layout;
	std::vector<vk::ShaderModule> modules;

	explicit Synthetics(vk::Device owner): device(owner) {
		const vk::PushConstantRange range {.stageFlags = vk::ShaderStageFlagBits::eCompute, .size = 8};
		const vk::PipelineLayoutCreateInfo layout_info {.pushConstantRangeCount = 1, .pPushConstantRanges = &range};
		Require(device.createPipelineLayout(&layout_info, nullptr, &layout) == vk::Result::eSuccess,
		        "createPipelineLayout failed");
		for (uint32_t i = 0; i < Synthetic; i++) {
			const auto code = SyntheticShader(i);
			const vk::ShaderModuleCreateInfo info {.codeSize = code.size() * sizeof(uint32_t), .pCode = code.data()};
			vk::ShaderModule module;
			Require(device.createShaderModule(&info, nullptr, &module) == vk::Result::eSuccess,
			        "createShaderModule failed");
			modules.push_back(module);
		}
	}

	~Synthetics() {
		for (const auto module: modules) device.destroyShaderModule(module, nullptr);
		device.destroyPipelineLayout(layout, nullptr);
	}

	Synthetics(const Synthetics&)            = delete;
	Synthetics& operator=(const Synthetics&) = delete;

	vk::Result Create(vk::PipelineCache cache, uint32_t index, bool lookup, bool renderer = false) const {
		vk::ComputePipelineCreateInfo info {
		    .stage  = {.stage = vk::ShaderStageFlagBits::eCompute, .module = modules[index], .pName = "main"},
		    .layout = layout};
		if (lookup) info.flags = vk::PipelineCreateFlagBits::eFailOnPipelineCompileRequired;
		vk::Pipeline pipeline;
		if (renderer) {
			const auto result = MemoryTelemetry::Create(device, cache, info, pipeline);
			MemoryTelemetry::Destroy(device, pipeline);
			return result;
		}
		const auto   result = device.createComputePipelines(cache, 1, &info, nullptr, &pipeline);
		if (pipeline) device.destroyPipeline(pipeline, nullptr);
		return result;
	}

	uint32_t Found(vk::PipelineCache cache) const {
		uint32_t found = 0;
		for (uint32_t i = 0; i < Synthetic; i++) {
			const auto result = Create(cache, i, true);
			Check(result == vk::Result::eSuccess || result == vk::Result::ePipelineCompileRequired,
			      "a synthetic cache lookup returned " + vk::to_string(result));
			found += result == vk::Result::eSuccess;
		}
		return found;
	}
};

std::vector<uint8_t> CacheData(vk::Device device, vk::PipelineCache cache) {
	size_t size = 0;
	Require(device.getPipelineCacheData(cache, &size, nullptr) == vk::Result::eSuccess, "pipeline cache size query failed");
	std::vector<uint8_t> data(size);
	const auto           result = device.getPipelineCacheData(cache, &size, data.data());
	Require(result == vk::Result::eSuccess, "getPipelineCacheData returned " + vk::to_string(result));
	data.resize(size);
	return data;
}

vk::PipelineCache CreateCache(vk::Device device, std::span<const uint8_t> data) {
	const vk::PipelineCacheCreateInfo info {.initialDataSize = data.size(), .pInitialData = data.empty() ? nullptr : data.data()};
	vk::PipelineCache                 cache;
	const auto                        result = device.createPipelineCache(&info, nullptr, &cache);
	Require(result == vk::Result::eSuccess, "createPipelineCache returned " + vk::to_string(result));
	return cache;
}

std::vector<fs::path> Seeds() {
	std::vector<fs::path> seeds;
	const char*           list = std::getenv("KYTY_DRIVER_CACHE_SEEDS");
	if (list == nullptr) return seeds;
#if defined(_WIN32)
	constexpr char separator = ';';
#else
	constexpr char separator = ':';
#endif
	std::string_view rest(list);
	while (!rest.empty()) {
		const auto end = rest.find(separator);
		if (end != 0) seeds.emplace_back(std::string(rest.substr(0, end)));
		if (end == std::string_view::npos) break;
		rest.remove_prefix(end + 1);
	}
	return seeds;
}

std::optional<int> GpuRoundTrip(const fs::path& dir) {
	const auto seeds = Seeds();
	const auto path  = dir / "driver.bin";
	const auto renderer_path = dir / "renderer.bin";
	std::string signature;
	uint64_t    saved_size = 0;
	{
		KytyShimTests::TestVulkanDevice first;
		if (const auto* unavailable = first.InitializeForDriverCache()) {
			const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr || !seeds.empty();
			std::fprintf(stderr, "%s: %s, no usable Vulkan device (%s)\n", Name, required ? "FAILED" : "GPU part skipped",
			             unavailable);
			if (required) return 1;
			return std::nullopt;
		}
		const auto device = first.graphics.device;
		signature         = DeviceSignature(first.graphics.GetPhysicalDeviceProperties());
		auto cache        = CreateCache(device, {});
		for (const auto& seed: seeds) {
			DriverCacheFile::Payload data;
			const auto               started = std::chrono::steady_clock::now();
			Require(DriverCacheFile::Read(seed, signature, data) == DriverCacheFile::ReadResult::Loaded,
			        "seed " + seed.string() + " does not load with this device's signature");
			auto seeded = CreateCache(device, data.Bytes());
			Require(device.mergePipelineCaches(cache, 1, &seeded) == vk::Result::eSuccess, "mergePipelineCaches failed");
			device.destroyPipelineCache(seeded, nullptr);
			std::fprintf(stderr, "%s: seed %s, %zu bytes, merged in %.1f s\n", Name, seed.string().c_str(), data.size,
			             Seconds(started));
		}
		const Synthetics synthetics(device);
		MemoryTelemetry::OpenRendererPipelineCache(device, first.graphics.GetPhysicalDeviceProperties(),
		                                          renderer_path, first.graphics.pipeline_cache_lookup_enabled);
		const auto renderer_result = synthetics.Create({}, 0, false, true);
		MemoryTelemetry::CloseRendererPipelineCache(device);
		Check(renderer_result == vk::Result::eSuccess && fs::is_regular_file(renderer_path),
		      "the uncached renderer pipeline did not save its driver cache");
		for (uint32_t i = 0; i < Synthetic; i++) {
			Require(synthetics.Create(cache, i, false) == vk::Result::eSuccess, "a synthetic pipeline did not compile");
		}
		auto payload = CacheData(device, cache);
		device.destroyPipelineCache(cache, nullptr);
		saved_size         = payload.size();
		const auto started = std::chrono::steady_clock::now();
		Check(DriverCacheFile::Write(path, signature, payload) == DriverCacheFile::WriteResult::Written,
		      "write the driver cache");
		std::fprintf(stderr, "%s: saved %llu bytes (%.2f GiB) in %.1f s\n", Name,
		             static_cast<unsigned long long>(saved_size), static_cast<double>(saved_size) / FourGiB * 4.0,
		             Seconds(started));
		if (!seeds.empty()) Check(saved_size > FourGiB, "the seeded cache is larger than 4 GiB");
	}
	KytyShimTests::TestVulkanDevice second;
	Require(second.InitializeForDriverCache() == nullptr, "the second device did not open");
	const auto device = second.graphics.device;
	Require(DeviceSignature(second.graphics.GetPhysicalDeviceProperties()) == signature,
	        "the second device has another signature");
	const Synthetics synthetics(device);
	const bool       cpu_driver     = second.graphics.GetPhysicalDeviceProperties().deviceType == vk::PhysicalDeviceType::eCpu;
	const bool       lookup_enabled = second.graphics.pipeline_cache_lookup_enabled && !cpu_driver;
	uint32_t         control        = 0;
	if (lookup_enabled) {
		auto empty = CreateCache(device, {});
		MemoryTelemetry::OpenRendererPipelineCache(device, second.graphics.GetPhysicalDeviceProperties(),
		                                          renderer_path, lookup_enabled);
		const auto result = synthetics.Create({}, 0, true, true);
		MemoryTelemetry::CloseRendererPipelineCache(device);
		Check(result == vk::Result::eSuccess, "the renderer pipeline did not restore without driver compilation");
		control    = synthetics.Found(empty);
		device.destroyPipelineCache(empty, nullptr);
	}
	DriverCacheFile::Payload data;
	auto                     started = std::chrono::steady_clock::now();
	Require(DriverCacheFile::Read(path, signature, data) == DriverCacheFile::ReadResult::Loaded, "read the driver cache");
	Check(data.size == saved_size, "loaded size equals saved size");
	std::fprintf(stderr, "%s: read %zu bytes in %.1f s\n", Name, data.size, Seconds(started));
	started            = std::chrono::steady_clock::now();
	auto       cache   = CreateCache(device, data.Bytes());
	const auto created = Seconds(started);
	const auto found   = lookup_enabled ? synthetics.Found(cache) : 0;
	auto       again   = CacheData(device, cache);
	device.destroyPipelineCache(cache, nullptr);
	std::fprintf(stderr, "%s: driver loaded the cache in %.1f s and re-serialized %zu bytes (%s)\n", Name, created,
	             again.size(), Same(data, again) ? "identical" : "different bytes");
	Check(again.size() == data.size, "the reloaded cache re-serializes to the saved size");
	if (!lookup_enabled) {
		std::fprintf(stderr, "%s: cache lookup check unavailable because %s\n", Name,
		             cpu_driver ? "software Vulkan driver does not persist pipelines across VkPipelineCache"
		                        : "pipelineCreationCacheControl is unsupported");
	} else {
		const bool isolated = second.graphics.pipeline_binary_internal_cache_disabled;
		std::fprintf(stderr,
		             "%s: %u of %u synthetic pipelines found without compiling, %u in an empty cache "
		             "(driver internal cache control %s)\n",
		             Name, found, Synthetic, control, isolated ? "enabled" : "unavailable");
		if (isolated) Check(control == 0, "an empty cache found pipelines while the internal cache was disabled");
		if (control == 0) {
			Check(found == Synthetic, "every synthetic pipeline is found in the reloaded cache");
		} else if (!isolated) {
			std::fprintf(stderr, "%s: cache lookup check unavailable because the driver populated the empty control\n",
			             Name);
		}
	}
	fs::remove(path);
	return std::nullopt;
}

}

extern "C" int RunKytyDriverCacheFileTest(int argc, char** argv) {
	try {
		const char* base = std::getenv("KYTY_DRIVER_CACHE_FILE_DIR");
		const auto  dir  = (base != nullptr ? fs::path(base) : fs::temp_directory_path()) /
		                 fmt::format("{}-{}", Name, std::chrono::steady_clock::now().time_since_epoch().count());
		fs::create_directories(dir);
		const bool          large = argc > 1 && std::string_view(argv[1]) == "large";
		std::optional<int> gpu;
		if (large) {
			LargeRoundTrip(dir);
		} else {
			RoundTrips(dir);
			Rejections(dir);
			gpu = GpuRoundTrip(dir);
		}
		std::error_code ignored;
		fs::remove_all(dir, ignored);
		if (gpu && *gpu != 0) return *gpu;
		if (g_failures != 0) {
			std::fprintf(stderr, "%s: %d failures\n", Name, g_failures);
			return 1;
		}
		std::fprintf(stderr, "%s: ok\n", Name);
		return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "FAILED: %s: %s\n", Name, error.what());
		return 1;
	}
}
