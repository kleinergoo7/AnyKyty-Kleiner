#include "prx/libSceAgcDriver/KytyShim/src/Runtime.hpp"
#include "TestVulkanDevice.h"

#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineLibrary.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/window.h"

#include <fmt/format.h>
#include <spirv-tools/libspirv.hpp>
#include <xxhash.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace fs = std::filesystem;

constexpr const char* Name = "kyty_shim_graphics_pipeline_binaries";

constexpr std::array<uint32_t, 91> RectListVertexSpirv {
	0x07230203u, 0x00010600u, 0x00070000u, 0x00000011u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0003000eu,
	0x00000000u, 0x00000001u, 0x0006000fu, 0x00000000u, 0x00000001u, 0x6e69616du, 0x00000000u, 0x00000002u,
	0x00050048u, 0x00000003u, 0x00000000u, 0x0000000bu, 0x00000000u, 0x00030047u, 0x00000003u, 0x00000002u,
	0x00020013u, 0x00000004u, 0x00030021u, 0x00000005u, 0x00000004u, 0x00040015u, 0x00000006u, 0x00000020u,
	0x00000001u, 0x00030016u, 0x00000007u, 0x00000020u, 0x00040017u, 0x00000008u, 0x00000007u, 0x00000004u,
	0x0004002bu, 0x00000006u, 0x00000009u, 0x00000000u, 0x0004002bu, 0x00000007u, 0x0000000au, 0x00000000u,
	0x0004002bu, 0x00000007u, 0x0000000bu, 0x3f800000u, 0x0003001eu, 0x00000003u, 0x00000008u, 0x00040020u,
	0x0000000cu, 0x00000003u, 0x00000003u, 0x00040020u, 0x0000000du, 0x00000003u, 0x00000008u, 0x0004003bu,
	0x0000000cu, 0x00000002u, 0x00000003u, 0x00050036u, 0x00000004u, 0x00000001u, 0x00000000u, 0x00000005u,
	0x000200f8u, 0x0000000eu, 0x00070050u, 0x00000008u, 0x0000000fu, 0x0000000au, 0x0000000au, 0x0000000au,
	0x0000000bu, 0x00050041u, 0x0000000du, 0x00000010u, 0x00000002u, 0x00000009u, 0x0003003eu, 0x00000010u,
	0x0000000fu, 0x000100fdu, 0x00010038u,
};

struct BinaryKeyDisk {
	uint32_t                                                  size = 0;
	std::array<uint8_t, VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR> bytes {};
};

struct BinaryHeaderDisk {
	std::array<char, 8> magic {};
	BinaryKeyDisk       device {};
	BinaryKeyDisk       pipeline {};
	uint32_t            count = 0;
};
static_assert(sizeof(BinaryHeaderDisk) == 84);

struct BinaryRecordDisk {
	BinaryKeyDisk key {};
	uint32_t      size     = 0;
	uint64_t      checksum = 0;
};
static_assert(sizeof(BinaryRecordDisk) == 48);

void Require(bool condition, const std::string& message) {
	if (condition) return;
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, message.c_str());
	std::exit(1);
}

int g_failures = 0;

void Check(bool condition, const std::string& message) {
	if (condition) return;
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, message.c_str());
	g_failures++;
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
	std::printf("%s: skipped, %s\n", Name, why);
	return 77;
}

std::vector<uint32_t> BuildFragmentSpirv(uint32_t variant, uint32_t steps) {
	const float base = 0.25f + static_cast<float>(variant % 251u) * 0.003f;
	const float inc  = 0.0001f + static_cast<float>((variant / 251u) + 1u) * 0.00001f;
	std::string text = fmt::format(R"(
               OpCapability Shader
               OpMemoryModel Logical GLSL450
               OpEntryPoint Fragment %main "main" %out_color %frag_coord
               OpExecutionMode %main OriginUpperLeft
               OpDecorate %out_color Location 0
               OpDecorate %frag_coord BuiltIn FragCoord
       %void = OpTypeVoid
         %fn = OpTypeFunction %void
      %float = OpTypeFloat 32
       %vec4 = OpTypeVector %float 4
   %ptr_vec4 = OpTypePointer Output %vec4
%ptr_in_vec4 = OpTypePointer Input %vec4
  %out_color = OpVariable %ptr_vec4 Output
 %frag_coord = OpVariable %ptr_in_vec4 Input
       %c_a  = OpConstant %float {:.8f}
       %c_b  = OpConstant %float {:.8f}
       %one  = OpConstant %float 1.0
      %va_c  = OpConstantComposite %vec4 %c_a %c_b %c_a %one
      %vb_c  = OpConstantComposite %vec4 %c_b %one %c_a %c_b
)",
	                               base, inc);
	for (uint32_t k = 0; k < 8u; k++) {
		const float val = 0.125f + static_cast<float>((variant * 7u + k * 13u) % 509u) * 0.0017f;
		text += fmt::format("       %k_{} = OpConstant %float {:.8f}\n", k, val);
	}
	for (uint32_t k = 0; k < 8u; k++) {
		text += fmt::format("      %kv_{} = OpConstantComposite %vec4 %k_{} %k_{} %k_{} %k_{}\n", k, k, (k + 1u) % 8u,
		                    (k + 3u) % 8u, (k + 5u) % 8u);
	}
	text += R"(
       %main = OpFunction %void None %fn
      %entry = OpLabel
        %pos = OpLoad %vec4 %frag_coord
        %va0 = OpFMul %vec4 %pos %va_c
        %vb0 = OpFMul %vec4 %pos %vb_c
)";
	std::string a_prev = "%va0";
	std::string b_prev = "%vb0";
	for (uint32_t i = 0; i < steps; i++) {
		const std::string ab  = fmt::format("%ab_{}", i);
		const std::string mix = fmt::format("%mix_{}", i);
		const std::string nx  = fmt::format("%nx_{}", i);
		const std::string ny  = fmt::format("%ny_{}", i);
		text += fmt::format("       {} = OpFMul %vec4 {} {}\n", ab, a_prev, b_prev);
		text += fmt::format("       {} = OpFAdd %vec4 {} %kv_{}\n", mix, ab, i % 8u);
		text += fmt::format("       {} = OpFAdd %vec4 {} %pos\n", nx, mix);
		text += fmt::format("       {} = OpFSub %vec4 {} {}\n", ny, b_prev, nx);
		a_prev = nx;
		b_prev = ny;
	}
	text += fmt::format("               OpStore %out_color {}\n", a_prev);
	text += R"(
               OpReturn
               OpFunctionEnd
)";
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::vector<uint32_t> spirv;
	Require(tools.Assemble(text, &spirv), "fragment shader assembly failed");
	return spirv;
}

bool ContainsDictionaryKey(const BinaryKeyDisk& key) {
	if (key.size == 0 || key.size > key.bytes.size()) return false;
	const std::string_view view(reinterpret_cast<const char*>(key.bytes.data()), key.size);
	return view.find("_NVDICT_") != std::string_view::npos;
}

struct ParsedBinaryFile {
	BinaryHeaderDisk              header {};
	std::vector<BinaryRecordDisk> records;
	std::vector<std::vector<uint8_t>> blobs;
	bool                          has_dict = false;
	bool                          valid    = false;
};

ParsedBinaryFile ReadBinaryFile(const fs::path& path) {
	ParsedBinaryFile out;
	std::ifstream    file(path, std::ios::binary | std::ios::ate);
	if (!file) return out;
	const auto sz = static_cast<size_t>(file.tellg());
	if (sz < sizeof(BinaryHeaderDisk)) return out;
	std::vector<uint8_t> raw(sz);
	file.seekg(0);
	if (!file.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(sz))) return out;
	std::memcpy(&out.header, raw.data(), sizeof(BinaryHeaderDisk));
	const std::string_view magic(out.header.magic.data(), strnlen(out.header.magic.data(), out.header.magic.size()));
	if (magic != "KYTYCB2" && magic != "KYTYCB1") return out;
	if (sz < sizeof(BinaryHeaderDisk) + out.header.count * sizeof(BinaryRecordDisk)) return out;
	out.records.resize(out.header.count);
	std::memcpy(out.records.data(), raw.data() + sizeof(BinaryHeaderDisk),
	            out.header.count * sizeof(BinaryRecordDisk));
	const bool shared = magic == "KYTYCB2";
	size_t     offset = sizeof(BinaryHeaderDisk) + out.header.count * sizeof(BinaryRecordDisk);
	const auto dev_hash = XXH3_64bits(out.header.device.bytes.data(), out.header.device.size);
	for (const auto& rec: out.records) {
		if (ContainsDictionaryKey(rec.key)) out.has_dict = true;
		std::vector<uint8_t> blob;
		if (shared) {
			const auto rec_path =
			    path.parent_path() / fmt::format("{:016x}-{:016x}.rec", dev_hash, rec.checksum);
			std::ifstream rf(rec_path, std::ios::binary | std::ios::ate);
			if (!rf || static_cast<uint32_t>(rf.tellg()) != rec.size) return out;
			blob.resize(rec.size);
			rf.seekg(0);
			if (!rf.read(reinterpret_cast<char*>(blob.data()), static_cast<std::streamsize>(blob.size()))) return out;
		} else {
			if (offset + rec.size > raw.size()) return out;
			blob.assign(raw.begin() + static_cast<ptrdiff_t>(offset),
			            raw.begin() + static_cast<ptrdiff_t>(offset + rec.size));
			offset += rec.size;
		}
		out.blobs.push_back(std::move(blob));
	}
	out.valid = true;
	return out;
}

struct VulkanGplContext {
	GraphicContext graphics {};
	bool           has_binaries = false;

	bool Init() {
		std::string error;
		if (!CreateHeadlessVulkan(graphics, nullptr, error)) {
			std::fprintf(stderr, "%s: headless vulkan init failed: %s\n", Name, error.c_str());
			return false;
		}
		has_binaries = graphics.compute_pipeline_binaries && graphics.pipeline_library_enabled;
		if (!has_binaries) return false;
		graphics.pipeline_library_enabled      = true;
		graphics.pipeline_cache_lookup_enabled = true;
		return true;
	}
};

ShaderModule MakeShader(vk::Device device, std::span<const uint32_t> spirv, ShaderType stage, uint64_t hash) {
	ShaderModule mod {};
	mod.info.stage       = stage;
	mod.info.shader_hash = hash;
	mod.spirv_words      = static_cast<uint32_t>(spirv.size());
	vk::ShaderModuleCreateInfo info {.codeSize = spirv.size() * sizeof(uint32_t), .pCode = spirv.data()};
	mod.module = Checked(device.createShaderModule(info), "createShaderModule");
	return mod;
}

GraphicsPipelineKey MakeGraphicsKey(uint64_t vs_id, uint64_t ps_id) {
	GraphicsPipelineKey key {};
	key.stage_ids                         = {vs_id, 0u, 0u, ps_id};
	key.rendering.color_count             = 1u;
	key.rendering.color_formats[0]        = vk::Format::eR8G8B8A8Unorm;
	key.rendering.depth_format            = vk::Format::eUndefined;
	key.rendering.stencil_format          = vk::Format::eUndefined;
	key.static_params.samples             = 1u;
	key.static_params.polygon_mode        = vk::PolygonMode::eFill;
	key.static_params.topology            = vk::PrimitiveTopology::eTriangleList;
	key.static_params.depth_clip_enable   = true;
	key.static_params.color_mask[0]       = 0x0fu;
	key.static_params.color_srcblend[0]   = static_cast<uint32_t>(Prospero::BlendFactor::kOne);
	key.static_params.color_destblend[0]  = static_cast<uint32_t>(Prospero::BlendFactor::kZero);
	key.static_params.color_comb_fcn[0]   = static_cast<uint32_t>(Prospero::BlendOp::kAdd);
	return key;
}

bool TryRawRestoreWithAllRecords(vk::Device device, const fs::path& bin_path, vk::PipelineLayout layout,
                                 const ShaderModule& vs, const ShaderModule& ps, const GraphicsPipelineKey& key,
                                 vk::Result& out_result) {
	auto parsed = ReadBinaryFile(bin_path);
	if (!parsed.valid || parsed.records.empty()) return false;
	std::vector<vk::PipelineBinaryKeyKHR>  keys(parsed.records.size());
	std::vector<vk::PipelineBinaryDataKHR> data(parsed.records.size());
	for (size_t i = 0; i < parsed.records.size(); i++) {
		keys[i].keySize = parsed.records[i].key.size;
		std::memcpy(keys[i].key.data(), parsed.records[i].key.bytes.data(), parsed.records[i].key.size);
		data[i].dataSize = parsed.blobs[i].size();
		data[i].pData    = parsed.blobs[i].data();
	}
	const vk::PipelineBinaryKeysAndDataKHR kd {
	    .binaryCount         = static_cast<uint32_t>(keys.size()),
	    .pPipelineBinaryKeys = keys.data(),
	    .pPipelineBinaryData = data.data(),
	};
	const vk::PipelineBinaryCreateInfoKHR create_bin {.pKeysAndDataInfo = &kd};
	std::vector<vk::PipelineBinaryKHR>    handles(keys.size());
	vk::PipelineBinaryHandlesInfoKHR      created {.pipelineBinaryCount = static_cast<uint32_t>(handles.size()),
	                                               .pPipelineBinaries   = handles.data()};
	const auto                            bin_res = device.createPipelineBinariesKHR(&create_bin, nullptr, &created);
	if (bin_res != vk::Result::eSuccess) {
		out_result = bin_res;
		return false;
	}
	vk::PipelineBinaryInfoKHR binaries_info {.binaryCount       = created.pipelineBinaryCount,
	                                         .pPipelineBinaries = handles.data()};
	vk::GraphicsPipelineLibraryCreateInfoEXT lib_info {
	    .pNext = &binaries_info,
	    .flags = vk::GraphicsPipelineLibraryFlagBitsEXT::eFragmentShader,
	};
	vk::PipelineShaderStageCreateInfo stage_ci {
	    .stage  = vk::ShaderStageFlagBits::eFragment,
	    .module = ps.module,
	    .pName  = "main",
	};
	vk::PipelineDepthStencilStateCreateInfo ds {};
	vk::DynamicState dyn_states[] {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
	vk::PipelineDynamicStateCreateInfo dyn {.dynamicStateCount = 2, .pDynamicStates = dyn_states};
	vk::GraphicsPipelineCreateInfo gpci {
	    .pNext             = &lib_info,
	    .flags             = vk::PipelineCreateFlagBits::eLibraryKHR | vk::PipelineCreateFlagBits::eFailOnPipelineCompileRequired,
	    .stageCount        = 1,
	    .pStages           = &stage_ci,
	    .pDepthStencilState = &ds,
	    .pDynamicState     = &dyn,
	    .layout            = layout,
	};
	vk::Pipeline out_pipe = nullptr;
	out_result            = device.createGraphicsPipelines(nullptr, 1, &gpci, nullptr, &out_pipe);
	if (out_pipe) device.destroyPipeline(out_pipe);
	for (const auto h: handles) {
		if (h) device.destroyPipelineBinaryKHR(h, nullptr);
	}
	return out_result == vk::Result::eSuccess;
}

int RunChildSeed(const fs::path& dir) {
	VulkanGplContext ctx;
	if (!ctx.Init()) return NoDevice("missing required Vulkan extensions");
	const auto bins_dir = dir / "bins";
	fs::create_directories(bins_dir);
	ctx.graphics.compute_pipeline_binary_directory = bins_dir;

	const auto vs = MakeShader(ctx.graphics.device, RectListVertexSpirv, ShaderType::Vertex, 0x7665727400000301ull);
	const auto base_ps_spirv = BuildFragmentSpirv(0, 80);
	const auto ps            = MakeShader(ctx.graphics.device, base_ps_spirv, ShaderType::Pixel, 0x7069786500000302ull);

	const auto whole_key = MakeGraphicsKey(301u, 302u);
	const PipelineLibraries::Stages base_stages {&vs, nullptr, nullptr, &ps};
	PipelineCache::Pipeline whole_pipe {};
	whole_pipe.native_bindings = true;
	CreateGraphicsPipelineLayout(ctx.graphics, whole_pipe, whole_key, base_stages);
	PipelineCache::Pipeline alt_pipe {};
	alt_pipe.native_bindings = true;
	const auto alt_key       = MakeGraphicsKey(321u, 322u);
	const auto alt_ps_spirv  = BuildFragmentSpirv(99u, 80u);
	const auto alt_ps        = MakeShader(ctx.graphics.device, alt_ps_spirv, ShaderType::Pixel, 0x7069786500000322ull);
	const PipelineLibraries::Stages alt_stages {&vs, nullptr, nullptr, &alt_ps};
	CreateGraphicsPipelineLayout(ctx.graphics, alt_pipe, alt_key, alt_stages);
	std::set<fs::path> pre_whole_bins;
	for (const auto& e: fs::directory_iterator(bins_dir)) {
		if (e.path().extension() == ".bin") pre_whole_bins.insert(e.path().filename());
	}
	Checked(CreateGraphicsPipelineWhole(ctx.graphics, whole_pipe, whole_key, base_stages, nullptr, {}, whole_pipe.pipeline),
	        "seed whole graphics pipeline");
	std::string whole_301_name = "-";
	for (const auto& e: fs::directory_iterator(bins_dir)) {
		if (e.path().extension() == ".bin" && !pre_whole_bins.contains(e.path().filename())) {
			whole_301_name = e.path().filename().string();
			pre_whole_bins.insert(e.path().filename());
		}
	}
	Checked(CreateGraphicsPipelineWhole(ctx.graphics, alt_pipe, alt_key, alt_stages, nullptr, {}, alt_pipe.pipeline),
	        "seed alt whole graphics pipeline");
	std::string whole_321_name = "-";
	for (const auto& e: fs::directory_iterator(bins_dir)) {
		if (e.path().extension() == ".bin" && !pre_whole_bins.contains(e.path().filename())) {
			whole_321_name = e.path().filename().string();
			pre_whole_bins.insert(e.path().filename());
		}
	}

	std::array<vk::Pipeline, 4> libs {};
	const std::array parts {PipelineLibraryPart::VertexInput, PipelineLibraryPart::FragmentOutput,
	                        PipelineLibraryPart::FragmentShader, PipelineLibraryPart::PreRasterization};
	const auto gpl_key = MakeGraphicsKey(311u, 312u);
	PipelineCache::Pipeline gpl_layout {};
	gpl_layout.native_bindings = true;
	CreateGraphicsPipelineLayout(ctx.graphics, gpl_layout, gpl_key, base_stages);
	for (size_t i = 0; i < parts.size(); i++) {
		const auto built = CreateGraphicsPipelineLibrary(ctx.graphics, gpl_layout.pipeline_layout, true, gpl_key,
		                                                 base_stages, parts[i], nullptr, {});
		Require(static_cast<bool>(built.pipeline), "seed graphics_library failed");
		libs[i] = built.pipeline;
	}
	const auto linked = LinkGraphicsPipeline(ctx.graphics, gpl_layout.pipeline_layout, gpl_key, libs, {});
	Require(static_cast<bool>(linked), "seed LinkGraphicsPipeline failed");

	constexpr uint32_t MaxVariants   = 20u;
	constexpr uint32_t DictAfterGoal = 3u;
	uint32_t           dict_seen     = 0u;
	uint32_t           first_dict_at = 0u;
	uint32_t           max_rec_size  = 0u;
	struct SeedVariant {
		uint32_t    index = 0u;
		std::string bin_name;
	};
	std::vector<SeedVariant> saved_variants;
	std::vector<vk::Pipeline> live_pipelines;
	for (uint32_t i = 1; i <= MaxVariants; i++) {
		const auto spv  = BuildFragmentSpirv(i, 80u);
		const auto pmod = MakeShader(ctx.graphics.device, spv, ShaderType::Pixel, 0x7069786500001000ull + i);
		const PipelineLibraries::Stages st {&vs, nullptr, nullptr, &pmod};
		const auto key = MakeGraphicsKey(400u + i, 1000u + i);
		PipelineCache::Pipeline layout {};
		layout.native_bindings = true;
		CreateGraphicsPipelineLayout(ctx.graphics, layout, key, st);
		std::set<fs::path> before;
		for (const auto& e: fs::directory_iterator(bins_dir)) {
			if (e.path().extension() == ".bin") before.insert(e.path().filename());
		}
		const auto built = CreateGraphicsPipelineLibrary(ctx.graphics, layout.pipeline_layout, true, key, st,
		                                                 PipelineLibraryPart::FragmentShader, nullptr, {});
		Require(static_cast<bool>(built.pipeline), "seed variant fragment library failed");
		live_pipelines.push_back(built.pipeline);
		bool        this_has_dict = false;
		std::string created_name;
		for (const auto& e: fs::directory_iterator(bins_dir)) {
			if (e.path().extension() == ".bin" && !before.contains(e.path().filename())) {
				created_name      = e.path().filename().string();
				const auto parsed = ReadBinaryFile(e.path());
				for (const auto& rec: parsed.records) max_rec_size = std::max(max_rec_size, rec.size);
				if (parsed.valid && parsed.has_dict) this_has_dict = true;
			}
		}
		saved_variants.push_back({i, created_name});
		if (this_has_dict) {
			if (dict_seen == 0u) first_dict_at = i;
			dict_seen++;
			if (dict_seen >= DictAfterGoal) break;
		}
	}

	{
		std::ofstream meta(dir / "variants.txt", std::ios::binary | std::ios::trunc);
		meta << saved_variants.size() << " " << dict_seen << " " << first_dict_at << " " << whole_301_name << " "
		     << whole_321_name << "\n";
		for (const auto& v: saved_variants) {
			meta << v.index << " " << (v.bin_name.empty() ? "-" : v.bin_name) << "\n";
		}
	}
	std::printf("[diag-seed] device=%s internal_cache_disabled=%d compiled_variants=%zu max_rec_bytes=%u dict_seen=%u first_dict_at=%u\n",
	            ctx.graphics.physical_device_properties.deviceName.data(),
	            ctx.graphics.pipeline_binary_internal_cache_disabled ? 1 : 0, saved_variants.size(), max_rec_size,
	            dict_seen, first_dict_at);
	std::fflush(nullptr);
	std::_Exit(0);
}

int RunChildRestore(const fs::path& dir) {
	VulkanGplContext ctx;
	if (!ctx.Init()) return NoDevice("missing required Vulkan extensions");
	const auto bins_dir = dir / "bins";
	ctx.graphics.compute_pipeline_binary_directory = bins_dir;

	uint32_t variant_count = 0u;
	uint32_t dict_seeded   = 0u;
	uint32_t first_dict    = 0u;
	std::string whole_301_name;
	std::string whole_321_name;
	std::vector<std::pair<uint32_t, std::string>> variant_bins;
	{
		std::ifstream meta(dir / "variants.txt", std::ios::binary);
		Require(static_cast<bool>(meta >> variant_count >> dict_seeded >> first_dict >> whole_301_name >> whole_321_name),
		        "missing variants.txt");
		variant_bins.resize(variant_count);
		for (uint32_t k = 0; k < variant_count; k++) {
			Require(static_cast<bool>(meta >> variant_bins[k].first >> variant_bins[k].second), "bad variants.txt row");
		}
	}

	const auto vs            = MakeShader(ctx.graphics.device, RectListVertexSpirv, ShaderType::Vertex, 0x7665727400000301ull);
	const auto base_ps_spirv = BuildFragmentSpirv(0, 80);
	const auto ps            = MakeShader(ctx.graphics.device, base_ps_spirv, ShaderType::Pixel, 0x7069786500000302ull);

	const auto whole_key = MakeGraphicsKey(301u, 302u);
	const PipelineLibraries::Stages base_stages {&vs, nullptr, nullptr, &ps};
	PipelineCache::Pipeline whole_pipe {};
	whole_pipe.native_bindings = true;
	CreateGraphicsPipelineLayout(ctx.graphics, whole_pipe, whole_key, base_stages);
	Check(GraphicsPipelineWholeOnDisk(ctx.graphics, whole_pipe.pipeline_layout, whole_key, base_stages),
	      "whole graphics binary missing after hard exit");
	bool whole_restored = false;
	const auto whole_res = CreateGraphicsPipelineWhole(
	    ctx.graphics, whole_pipe, whole_key, base_stages, nullptr,
	    vk::PipelineCreateFlagBits::eFailOnPipelineCompileRequired, whole_pipe.pipeline, &whole_restored);
	Check(whole_res == vk::Result::eSuccess && whole_restored,
	      "whole graphics binary failed to restore across processes after hard exit");

	const auto gpl_key = MakeGraphicsKey(311u, 312u);
	PipelineCache::Pipeline gpl_layout {};
	gpl_layout.native_bindings = true;
	CreateGraphicsPipelineLayout(ctx.graphics, gpl_layout, gpl_key, base_stages);
	std::array<vk::Pipeline, 4> libs {};
	const std::array parts {PipelineLibraryPart::VertexInput, PipelineLibraryPart::FragmentOutput,
	                        PipelineLibraryPart::FragmentShader, PipelineLibraryPart::PreRasterization};
	for (size_t i = 0; i < parts.size(); i++) {
		const bool shader_part =
		    parts[i] == PipelineLibraryPart::PreRasterization || parts[i] == PipelineLibraryPart::FragmentShader;
		Check(GraphicsPipelineLibraryOnDisk(ctx.graphics, gpl_layout.pipeline_layout, gpl_key, base_stages, parts[i]) ==
		          shader_part,
		      "GraphicsPipelineLibraryOnDisk disagrees for part=" + std::to_string(static_cast<int>(parts[i])));
		const auto restored = CreateGraphicsPipelineLibrary(
		    ctx.graphics, gpl_layout.pipeline_layout, true, gpl_key, base_stages, parts[i], nullptr,
		    vk::PipelineCreateFlagBits::eFailOnPipelineCompileRequired);
		Check(static_cast<bool>(restored.pipeline) && restored.restored,
		      "graphics_library failed to restore across processes: part=" + std::to_string(static_cast<int>(parts[i])));
		libs[i] = restored.pipeline;
	}
	if (std::ranges::all_of(libs, [](vk::Pipeline p) { return static_cast<bool>(p); })) {
		const auto linked = LinkGraphicsPipeline(ctx.graphics, gpl_layout.pipeline_layout, gpl_key, libs, {});
		Check(static_cast<bool>(linked), "LinkGraphicsPipeline failed from restored libraries");
	}

	uint32_t ok_nodict = 0, fail_nodict = 0, ok_dict = 0, fail_dict = 0;
	uint32_t raw_with_dict_ok = 0, raw_with_dict_fail = 0;
	for (const auto& [i, bin_name]: variant_bins) {
		const auto spv  = BuildFragmentSpirv(i, 80u);
		const auto pmod = MakeShader(ctx.graphics.device, spv, ShaderType::Pixel, 0x7069786500001000ull + i);
		const PipelineLibraries::Stages st {&vs, nullptr, nullptr, &pmod};
		const auto key = MakeGraphicsKey(400u + i, 1000u + i);
		PipelineCache::Pipeline layout {};
		layout.native_bindings = true;
		CreateGraphicsPipelineLayout(ctx.graphics, layout, key, st);
		const auto lib = CreateGraphicsPipelineLibrary(
		    ctx.graphics, layout.pipeline_layout, true, key, st, PipelineLibraryPart::FragmentShader, nullptr,
		    vk::PipelineCreateFlagBits::eFailOnPipelineCompileRequired);
		const bool is_dict_region = (dict_seeded > 0u && i >= first_dict);
		if (lib.pipeline && lib.restored) {
			if (is_dict_region) ok_dict++;
			else ok_nodict++;
		} else {
			if (is_dict_region) fail_dict++;
			else fail_nodict++;
			if (bin_name != "-") {
				const auto bin_path = bins_dir / bin_name;
				const auto parsed   = ReadBinaryFile(bin_path);
				if (parsed.valid && parsed.has_dict) {
					vk::Result raw_res = vk::Result::eErrorUnknown;
					if (TryRawRestoreWithAllRecords(ctx.graphics.device, bin_path, layout.pipeline_layout, vs, pmod, key,
					                                raw_res)) {
						raw_with_dict_ok++;
					} else {
						raw_with_dict_fail++;
					}
				}
			}
		}
	}
	std::printf(
	    "[diag-restore] nodict ok=%u fail=%u | dict ok=%u fail=%u | raw_with_dict ok=%u fail=%u\n",
	    ok_nodict, fail_nodict, ok_dict, fail_dict, raw_with_dict_ok, raw_with_dict_fail);
	Check(fail_nodict == 0u && fail_dict == 0u,
	      fmt::format("graphics library binaries refused across process boundary (nodict_fail={}, dict_fail={})",
	                  fail_nodict, fail_dict));
	std::fflush(nullptr);
	return g_failures == 0 ? 0 : 1;
}

}

extern "C" int RunKytyGraphicsPipelineBinariesChild(const char* mode, const char* dir) {
	try {
		const Common::SoftExitScope soft_exit;
		KytyShim::StartRuntime();
		Common::InitializeThreads();
		const fs::path path(dir);
		if (std::string_view(mode) == "seed") return RunChildSeed(path);
		if (std::string_view(mode) == "restore") return RunChildRestore(path);
		throw std::runtime_error(std::string("unknown child mode: ") + mode);
	} catch (const std::exception& error) {
		std::fprintf(stderr, "%s: FAILED: %s\n", Name, error.what());
		return 1;
	}
}
