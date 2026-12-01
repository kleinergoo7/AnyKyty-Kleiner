#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/spirv.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

constexpr std::array<uint32_t, 19> VertexWords {
    0x7e000d05u, 0x080200f4u, 0x10020300u, 0x100202f4u, 0x060202f3u, 0x060400f3u, 0x10040500u, 0x060404f3u, 0x4c140a82u,
    0xe00c2000u, 0x8002060au, 0xbf8c3f70u, 0xe01c2000u, 0x80030605u, 0x7e060280u, 0x7e0802f2u, 0xf80008cfu, 0x04030201u,
    0xbf810000u,
};

constexpr std::array<uint32_t, 10> PixelWords {
    0x7e020281u, 0xe00c2000u, 0x80000201u, 0xbf8c3f70u, 0x7e0c0280u,
    0xe01c2000u, 0x80010206u, 0xf800180fu, 0x05040302u, 0xbf810000u,
};

const char* g_name     = "kyty_shim_generic_graphics_formatted";
int         g_failures = 0;

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "%s: FAILED %s\n", g_name, what.c_str());
	g_failures++;
}

struct Stage {
	IR::ResourcePlan           plan;
	IR::ResourceSpecialization shape;
	std::vector<uint32_t>      spirv;
	std::string                refusal;
	bool                       accepted = false;
};

Stage Compile(ShaderType stage, std::span<const uint32_t> code) {
	ShaderVertexInputInfo vertex {};
	ShaderPixelInputInfo  pixel {};
	pixel.target_output_mode[0] = 1;
	const std::vector<uint32_t> user(16, 0u);
	Recompiler::CompileOptions  options;
	options.stage            = stage;
	options.dump_ir          = false;
	options.user_data        = user;
	options.shader_hash      = stage == ShaderType::Vertex ? 0xf0a1u : 0xf0a2u;
	options.generic_graphics = true;
	if (stage == ShaderType::Vertex) {
		options.wave_size          = vertex.wave_size;
		options.user_data_base     = 8;
		options.input_info.vertex = &vertex;
	} else {
		options.input_info.pixel = &pixel;
	}
	Stage       result;
	const auto  source     = Recompiler::PrepareShaderSource(code, options);
	auto        translated = Recompiler::TranslateProgram(source.decoded, options);
	result.plan            = IR::ExtractResourcePlan(translated.program);
	const char* reason     = nullptr;
	result.accepted        = IR::GenericGraphicsShape(result.plan, result.shape, &reason);
	result.refusal         = reason != nullptr ? reason : "";
	if (result.accepted) result.spirv = Recompiler::CompileProgram(std::move(translated), options, result.shape, 0).spirv;
	return result;
}

std::string Validate(const std::vector<uint32_t>& spirv, bool& valid) {
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
		messages += message;
		messages += '\n';
	});
	spvtools::ValidatorOptions options;
	options.SetUniformBufferStandardLayout(true);
	options.SetScalarBlockLayout(true);
	valid = tools.Validate(spirv.data(), spirv.size(), options);
	return messages;
}

bool HasCapability(const std::vector<uint32_t>& spirv, uint32_t capability) {
	for (size_t at = 5; at < spirv.size();) {
		const auto count = spirv[at] >> 16u;
		if (count == 0u || at + count > spirv.size()) break;
		if ((spirv[at] & 0xffffu) == spv::OpCapability && count == 2u && spirv[at + 1u] == capability) return true;
		at += count;
	}
	return false;
}

void CheckStage(ShaderType type, std::span<const uint32_t> code, const char* name) {
	const auto        stage = Compile(type, code);
	const std::string label = name;
	Check(stage.accepted, label + ": the generic form of a stage reading and writing formatted buffers is accepted: " +
	                          stage.refusal);
	if (!stage.accepted) return;
	const auto& buffers = stage.plan.info.buffers;
	Check(buffers.size() == 2u && buffers[0].formatted && buffers[0].read && buffers[1].formatted && buffers[1].written,
	      label + ": the program reads one formatted buffer and writes another");
	constexpr auto live = IR::RuntimeBufferAddressing | IR::RuntimeBufferFormat;
	Check(stage.shape.buffers.size() == 2u &&
	          std::ranges::all_of(stage.shape.buffers, [](const auto& buffer) { return (buffer.packed_stride & live) == live; }),
	      label + ": both buffers read their address and their format from the V# at each draw");
	Check(!stage.spirv.empty(), label + ": the generic module compiles");
	if (stage.spirv.empty()) return;
	bool       valid    = false;
	const auto messages = Validate(stage.spirv, valid);
	Check(valid, label + ": the module validates with the uniform buffer standard and scalar block layouts: " + messages);
	Check(HasCapability(stage.spirv, spv::CapabilityStorageBuffer8BitAccess) &&
	          HasCapability(stage.spirv, spv::CapabilityStorageBuffer16BitAccess),
	      label + ": the live format reads and writes narrow components through 8 and 16 bit views");
	if (const char* directory = std::getenv("KYTY_FORMATTED_SPIRV_DIR")) {
		std::filesystem::create_directories(directory);
		std::ofstream out(std::filesystem::path(directory) / (label + ".spv"), std::ios::binary | std::ios::trunc);
		out.write(reinterpret_cast<const char*>(stage.spirv.data()), static_cast<std::streamsize>(stage.spirv.size() * 4u));
	}
	std::printf("%s: %s: generic module of %zu words with live formatted reads and writes\n", g_name, name,
	            stage.spirv.size());
}

}

int main() {
	try {
		ShaderInit();
		CheckStage(ShaderType::Vertex, VertexWords, "vertex");
		CheckStage(ShaderType::Pixel, PixelWords, "pixel");
	} catch (const std::exception& error) {
		Check(false, std::string("stopped: ") + error.what());
	}
	if (g_failures != 0) {
		std::fprintf(stderr, "%s: %d failure(s)\n", g_name, g_failures);
		return 1;
	}
	std::printf("%s: ok\n", g_name);
	return 0;
}
