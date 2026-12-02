#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/spirv.hpp>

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

constexpr std::array<uint32_t, 12> SamplePixel {
    0x7e0402f0u, 0x7e0602f0u, 0xf0800f08u, 0x00400402u, 0xbf8c3f70u, 0x7e100280u,
    0xe0781000u, 0x80030408u, 0x7e1202f2u, 0xf800180fu, 0x09090909u, 0xbf810000u,
};

constexpr std::array<uint32_t, 13> ComparePixel {
    0x7e0202f2u, 0x7e0402f0u, 0x7e0602f0u, 0xf0bc0108u, 0x00400401u, 0xbf8c3f70u, 0x7e100280u,
    0xe0701000u, 0x80030408u, 0x7e1202f2u, 0xf800180fu, 0x09090909u, 0xbf810000u,
};

constexpr std::array<uint32_t, 21> SampleVertex {
    0x7e000d05u, 0x080200f4u, 0x10020300u, 0x100202f4u, 0x060202f3u, 0x060400f3u, 0x10040500u,
    0x060404f3u, 0x7e0c02f0u, 0x7e0e02f0u, 0xf09c0f08u, 0x00820806u, 0xbf8c3f70u, 0x7e180280u,
    0xe0781000u, 0x8005080cu, 0x7e060280u, 0x7e0802f2u, 0xf80008cfu, 0x04030201u, 0xbf810000u,
};

constexpr std::array<uint32_t, 13> StorePixel {
    0x7e040280u, 0x7e060280u, 0x7e0802f2u, 0x7e0a02f0u, 0x7e0c02ffu, 0x3e800000u, 0x7e0e02f2u,
    0xf0201f08u, 0x00000402u, 0x7e1202f2u, 0xf800180fu, 0x09090909u, 0xbf810000u,
};

constexpr std::array<uint32_t, 9> AtomicPixel {
    0x7e040280u, 0x7e060280u, 0x7e080281u, 0xf0441108u, 0x00000402u, 0x7e1202f2u, 0xf800180fu, 0x09090909u, 0xbf810000u,
};

constexpr std::array<uint32_t, 9> FloatMinPixel {
    0x7e040280u, 0x7e060280u, 0x7e0802f2u, 0xf0781108u, 0x00000402u, 0x7e1202f2u, 0xf800180fu, 0x09090909u, 0xbf810000u,
};

constexpr std::array<uint32_t, 9> FloatMaxPixel {
    0x7e040280u, 0x7e060280u, 0x7e0802f2u, 0xf07c1108u, 0x00000402u, 0x7e1202f2u, 0xf800180fu, 0x09090909u, 0xbf810000u,
};

constexpr std::array<uint32_t, 12> AtomicVertex {
    0x7e000d05u, 0x7e0c0280u, 0x7e0e0280u, 0x7e100281u, 0xf0441108u, 0x00020806u,
    0x7e020280u, 0x7e060280u, 0x7e0802f2u, 0xf80008cfu, 0x04030100u, 0xbf810000u,
};

constexpr std::array<uint32_t, 31> SelectedSamplerPixel {
    0x7e080f02u, 0x36080881u, 0xbea0047eu, 0xbe8e147eu, 0xd760000cu, 0x00001d04u, 0xd4c2001cu, 0x0002080cu,
    0xbe9e241cu, 0x98a30d0cu, 0xf4200884u, 0x46000080u, 0xf42008c4u, 0x46000040u, 0xbf8cc07fu, 0x8f228422u,
    0x8f238523u, 0xf4280600u, 0x44000000u, 0xf42c0402u, 0x46000000u, 0xbf8cc07fu, 0xf0800f08u, 0x00c40802u,
    0xbf8c3f70u, 0x89fe1e7eu, 0xbf89ffe8u, 0xbefe0420u, 0xf800180fu, 0x0b0a0908u, 0xbf810000u,
};

const char* g_name     = "kyty_shim_generic_graphics_direct_shapes";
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

Stage Compile(ShaderType stage, std::span<const uint32_t> code, uint64_t hash, bool runtime_samplers = false) {
	ShaderVertexInputInfo vertex {};
	ShaderPixelInputInfo  pixel {};
	pixel.target_output_mode[0] = 1;
	const std::vector<uint32_t> user(16, 0u);
	Recompiler::CompileOptions  options;
	options.stage            = stage;
	options.dump_ir          = false;
	options.user_data        = user;
	options.shader_hash      = hash;
	options.generic_graphics = true;
	options.runtime_sampler_descriptors = runtime_samplers;
	if (stage == ShaderType::Vertex) {
		options.wave_size         = vertex.wave_size;
		options.user_data_base    = 8;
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

void CheckStage(ShaderType type, std::span<const uint32_t> code, uint64_t hash, const char* name, bool storage,
                size_t arms, bool float_atomic = false) {
	const auto        stage = Compile(type, code, hash);
	const std::string label = name;
	Check(stage.accepted, label + ": the generic form is accepted: " + stage.refusal);
	if (!stage.accepted) return;
	Check(stage.plan.info.images.size() == 1u, label + ": the program reads or writes one direct image");
	if (stage.plan.info.images.size() != 1u) return;
	const auto& root = stage.shape.images[0];
	if (storage) {
		const auto first = stage.plan.info.images[0].atomic ? Prospero::TextureNumericClass::Uint
		                                                    : Prospero::TextureNumericClass::Float;
		Check(!root.heap && root.indirect_root == 0u && root.indirect_mapping_offset == IR::RuntimeImageBank &&
		          root.numeric_class == first,
		      label + ": the direct storage image is an arm chosen by a bank word");
	} else {
		Check(root.heap && root.indirect_root == 0u && root.indirect_mapping_offset == stage.plan.srt_reads.size(),
		      label + ": the direct T# is read through the heap words placed after the SRT");
	}
	Check(stage.shape.images.size() == 1u + arms,
	      label + ": the image has " + std::to_string(arms) + " fixed arms, it has " +
	          std::to_string(stage.shape.images.size() - 1u));
	for (size_t i = 1; i < stage.shape.images.size(); ++i) {
		const auto& arm = stage.shape.images[i];
		Check(arm.indirect_root == 0u && arm.heap == root.heap && arm.indirect_mapping_offset == root.indirect_mapping_offset,
		      label + ": every arm belongs to the root image");
	}
	if (stage.plan.info.images[0].atomic && stage.shape.images.size() == 2u)
		Check(root.conversion_format == Prospero::BufferFormat::kInvalid &&
		          stage.shape.images[1].conversion_format == Prospero::BufferFormat::k8UInt &&
		          stage.shape.images[1].numeric_class == Prospero::TextureNumericClass::Uint,
		      label + ": the atomic image has an R32 arm and an 8-bit arm");
	Check(!stage.spirv.empty(), label + ": the generic module compiles");
	if (stage.spirv.empty()) return;
	bool       valid    = false;
	const auto messages = Validate(stage.spirv, valid);
	Check(valid, label + ": the module validates with the uniform buffer standard and scalar block layouts: " + messages);
	if (stage.plan.info.images[0].atomic) {
		const auto count = [&](spv::Op op) {
			size_t found = 0;
			for (size_t at = 5; at < stage.spirv.size(); at += std::max<uint32_t>(stage.spirv[at] >> 16u, 1u))
				found += (stage.spirv[at] & 0xffffu) == static_cast<uint32_t>(op) ? 1u : 0u;
			return found;
		};
		const auto has = [&](spv::Op op) { return count(op) != 0u; };
		if (float_atomic)
			Check(has(spv::OpSwitch) && has(spv::OpImageTexelPointer) && has(spv::OpAtomicCompareExchange) &&
			          !has(spv::OpImageRead) && !has(spv::OpImageWrite),
			      label + ": the float atomic updates the R32 arm and its 8-bit arm returns zero without touching the image");
		else
			Check(has(spv::OpSwitch) && count(spv::OpImageTexelPointer) == 2u && !has(spv::OpImageRead) &&
			          !has(spv::OpImageWrite) && !has(spv::OpGroupNonUniformElect),
			      label + ": the module switches on the bank word between two 32-bit texel atomics, the 8-bit arm without a "
			              "read-modify-write");
	}
	std::printf("%s: %s: %zu arms, generic module of %zu words\n", g_name, name, arms, stage.spirv.size());
}

void CheckSamplerSister() {
	const std::string label = "pixel sampler chosen in a table";
	const auto        plain = Compile(ShaderType::Pixel, SelectedSamplerPixel, 0xd1a9u);
	Check(plain.accepted, label + ": the generic form is accepted: " + plain.refusal);
	Check(IR::HasIndirectSamplers(plain.plan), label + ": the generic form reads a sampler chosen in a memory table");
	const auto sister = Compile(ShaderType::Pixel, SelectedSamplerPixel, 0xd1a9u, true);
	Check(sister.accepted, label + ": the gg+rs form is accepted: " + sister.refusal);
	if (!sister.accepted) return;
	Check(!IR::HasIndirectSamplers(sister.plan) &&
	          std::ranges::any_of(sister.plan.info.samplers, [](const IR::SamplerResource& sampler) { return sampler.runtime_descriptor; }),
	      label + ": the gg+rs form reads its sampler at run time");
	Check(!sister.spirv.empty(), label + ": the gg+rs module compiles");
	if (sister.spirv.empty()) return;
	bool       valid    = false;
	const auto messages = Validate(sister.spirv, valid);
	Check(valid, label + ": the gg+rs module validates with the uniform buffer standard and scalar block layouts: " + messages);
	std::printf("%s: %s: gg+rs module of %zu words, %zu samplers\n", g_name, label.c_str(), sister.spirv.size(),
	            sister.plan.info.samplers.size());
}

}

int main() {
	try {
		ShaderInit();
		CheckStage(ShaderType::Pixel, SamplePixel, 0xd1a1u, "pixel sample", false, 3u);
		CheckStage(ShaderType::Pixel, ComparePixel, 0xd1a2u, "pixel depth compare", false, 1u);
		CheckStage(ShaderType::Vertex, SampleVertex, 0xd1a3u, "vertex sample", false, 3u);
		CheckStage(ShaderType::Pixel, StorePixel, 0xd1a4u, "pixel storage", true, 1u);
		CheckStage(ShaderType::Pixel, AtomicPixel, 0xd1a5u, "pixel atomic", true, 1u);
		CheckStage(ShaderType::Pixel, FloatMinPixel, 0xd1a6u, "pixel float min atomic", true, 1u, true);
		CheckStage(ShaderType::Pixel, FloatMaxPixel, 0xd1a7u, "pixel float max atomic", true, 1u, true);
		CheckStage(ShaderType::Vertex, AtomicVertex, 0xd1a8u, "vertex atomic", true, 1u);
		CheckSamplerSister();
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
