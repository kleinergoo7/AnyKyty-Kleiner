#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <spirv-tools/libspirv.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <span>
#include <string>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

constexpr std::array<uint32_t, 87> TwoAttributes {
    0xf4040404u, 0xfa000000u, 0xbe9c03ffu, 0x022c0204u, 0xbe9d03ffu, 0x0fac03acu, 0x7e000d05u, 0x080200f4u, 0x10020300u,
    0x100202f4u, 0x060202f3u, 0x060400f3u, 0x10040500u, 0x060404f3u, 0xbf8cc07fu, 0x8f208410u, 0x8720ff20u, 0x000001f0u,
    0xf4080505u, 0x40000000u, 0x93a1ff10u, 0x00070007u, 0x93a2ff10u, 0x00020005u, 0x8f228422u, 0x8822ff22u, 0x000c0000u,
    0x94a4221cu, 0x8f238c21u, 0xbf8cc07fu, 0x8726ff17u, 0xfff80000u, 0x88262326u, 0x88262426u, 0xbf068021u, 0x85172617u,
    0x93a7ff10u, 0x000c000eu, 0x93a8ff10u, 0x0001001au, 0xbf068028u, 0x85aa807eu, 0xd501000au, 0x00aa0b08u, 0xe00c2000u,
    0x27050b0au, 0x8f2c8411u, 0x872cff2cu, 0x000001f0u, 0xf4080605u, 0x58000000u, 0x93adff11u, 0x00070007u, 0x93aeff11u,
    0x00020005u, 0x8f2e842eu, 0x882eff2eu, 0x000c0000u, 0x94b02e1cu, 0x8f2f8c2du, 0xbf8cc07fu, 0x8732ff1bu, 0xfff80000u,
    0x88322f32u, 0x88323032u, 0xbf06802du, 0x851b321bu, 0x93b3ff11u, 0x000c000eu, 0x93b4ff11u, 0x0001001au, 0xbf068034u,
    0x85b6807eu, 0xd501000au, 0x00da0b08u, 0xe00c2000u, 0x33060f0au, 0xbf8c3f70u, 0xe01c2000u, 0x80030b05u, 0xe01c2010u,
    0x80030f05u, 0x7e060280u, 0x7e0802f2u, 0xf80008cfu, 0x04030201u, 0xbf810000u,
};

constexpr std::array<uint32_t, 54> OneAttribute {
    0xf4000404u, 0xfa000000u, 0xbe9c03ffu, 0x022c0204u, 0xbe9d03ffu, 0x0fac03acu, 0x7e000d05u, 0x080200f4u, 0x10020300u,
    0x100202f4u, 0x060202f3u, 0x060400f3u, 0x10040500u, 0x060404f3u, 0xbf8cc07fu, 0x8f208410u, 0x8720ff20u, 0x000001f0u,
    0xf4080505u, 0x40000000u, 0x93a1ff10u, 0x00070007u, 0x93a2ff10u, 0x00020005u, 0x8f228422u, 0x8822ff22u, 0x000c0000u,
    0x94a4221cu, 0x8f238c21u, 0xbf8cc07fu, 0x8726ff17u, 0xfff80000u, 0x88262326u, 0x88262426u, 0xbf068021u, 0x85172617u,
    0x93a7ff10u, 0x000c000eu, 0x93a8ff10u, 0x0001001au, 0xbf068028u, 0x85aa807eu, 0xd501000au, 0x00aa0b08u, 0xe00c2000u,
    0x27050b0au, 0xbf8c3f70u, 0xe01c2000u, 0x80030b05u, 0x7e060280u, 0x7e0802f2u, 0xf80008cfu, 0x04030201u, 0xbf810000u,
};

const char* g_name     = "kyty_shim_generic_graphics_vertex_fetch";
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

ShaderVertexInputInfo DynamicFetchInput() {
	ShaderVertexInputInfo vertex {};
	vertex.has_dynamic_vertex_fetch = true;
	vertex.fetch_attrib_reg         = 0;
	vertex.fetch_buffer_reg         = 2;
	return vertex;
}

Stage Compile(std::span<const uint32_t> code, bool generic) {
	const auto                  vertex = DynamicFetchInput();
	const std::vector<uint32_t> user(16, 0u);
	Recompiler::CompileOptions  options;
	options.stage              = ShaderType::Vertex;
	options.dump_ir            = false;
	options.user_data          = user;
	options.shader_hash        = 0xf0f3u + code.size();
	options.generic_graphics   = generic;
	options.wave_size          = vertex.wave_size;
	options.user_data_base     = 8;
	options.input_info.vertex  = &vertex;
	Stage      result;
	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	result.plan           = IR::ExtractResourcePlan(translated.program);
	if (!generic) {
		result.accepted = true;
		return result;
	}
	const char* reason = nullptr;
	result.accepted    = IR::GenericGraphicsShape(result.plan, result.shape, &reason);
	result.refusal     = reason != nullptr ? reason : "";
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

uint32_t Instructions(const std::vector<uint32_t>& spirv) {
	uint32_t count = 0;
	for (size_t at = 5; at < spirv.size();) {
		const auto words = spirv[at] >> 16u;
		if (words == 0u) break;
		at += words;
		count++;
	}
	return count;
}

Stage CheckGeneric(std::span<const uint32_t> code, uint32_t attributes, const std::string& label) {
	auto stage = Compile(code, true);
	Check(stage.accepted, label + ": the generic form of a vertex shader with an embedded fetch and no recorded "
	                              "vertex layout is accepted: " + stage.refusal);
	if (!stage.accepted) return stage;
	const auto& buffers = stage.plan.info.buffers;
	const auto  reads   = std::ranges::count_if(buffers, [](const auto& buffer) { return buffer.formatted && buffer.read; });
	const auto  writes  = std::ranges::count_if(buffers, [](const auto& buffer) { return buffer.formatted && buffer.written; });
	Check(buffers.size() == attributes + 1u && reads == attributes && writes == 1,
	      label + ": each attribute is a formatted read of the V# its attribute word selects in the buffer table");
	Check(std::ranges::none_of(buffers, [&](const auto& buffer) {
		      return buffer.source < stage.plan.descriptor_sources.size() &&
		             stage.plan.descriptor_sources[buffer.source].indirect_descriptor.has_value();
	      }),
	      label + ": the V# of each attribute is walked from the user data, not searched in a table");
	constexpr auto live = IR::RuntimeBufferAddressing | IR::RuntimeBufferFormat | IR::RuntimeBufferStride;
	Check(stage.shape.buffers.size() == buffers.size() &&
	          std::ranges::all_of(stage.shape.buffers, [](const auto& buffer) { return (buffer.packed_stride & live) == live; }),
	      label + ": every attribute reads its address, stride and format from its V# at each draw");
	Check(!stage.spirv.empty(), label + ": the generic module compiles");
	if (stage.spirv.empty()) return stage;
	bool       valid    = false;
	const auto messages = Validate(stage.spirv, valid);
	Check(valid, label + ": the module validates with the uniform buffer standard and scalar block layouts: " + messages);
	return stage;
}

}

int main() {
	try {
		ShaderInit();
		const auto exact = Compile(TwoAttributes, false);
		Check(exact.accepted && exact.plan.info.buffers.size() == 3u,
		      "the exact form translates the embedded fetch as buffer reads without a recorded vertex layout");
		const auto one = CheckGeneric(OneAttribute, 1u, "one attribute");
		const auto two = CheckGeneric(TwoAttributes, 2u, "two attributes");
		if (!one.spirv.empty() && !two.spirv.empty()) {
			const auto words        = static_cast<int64_t>(two.spirv.size()) - static_cast<int64_t>(one.spirv.size());
			const auto instructions = static_cast<int64_t>(Instructions(two.spirv)) - Instructions(one.spirv);
			std::printf("%s: one attribute %zu words %u instructions, two attributes %zu words %u instructions; one more "
			            "attribute costs %lld words and %lld instructions\n",
			            g_name, one.spirv.size(), Instructions(one.spirv), two.spirv.size(), Instructions(two.spirv),
			            static_cast<long long>(words), static_cast<long long>(instructions));
		}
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
