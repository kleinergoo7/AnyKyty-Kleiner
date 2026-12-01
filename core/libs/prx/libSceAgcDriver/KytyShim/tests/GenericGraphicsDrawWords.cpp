#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <spirv-tools/libspirv.hpp>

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

constexpr std::array<uint32_t, 8> AliasPixel {
    0xc8080000u, 0xc8090001u, 0xc80e0402u, 0x7e080280u, 0x7e0a02f2u, 0xf800180fu, 0x05040302u, 0xbf810000u,
};

constexpr std::array<uint32_t, 21> SampleVertex {
    0x7e000d05u, 0x080200f4u, 0x10020300u, 0x100202f4u, 0x060202f3u, 0x060400f3u, 0x10040500u,
    0x060404f3u, 0x7e0c02f0u, 0x7e0e02f0u, 0xf09c0f08u, 0x00820806u, 0xbf8c3f70u, 0x7e180280u,
    0xe0781000u, 0x8005080cu, 0x7e060280u, 0x7e0802f2u, 0xf80008cfu, 0x04030201u, 0xbf810000u,
};

constexpr uint8_t SwappedMapping = 0x27u;

const char* g_name     = "kyty_shim_generic_graphics_draw_words";
int         g_failures = 0;

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "%s: FAILED %s\n", g_name, what.c_str());
	g_failures++;
}

template <typename Info>
std::vector<uint32_t> Key(const Info& info) {
	std::vector<uint32_t> key;
	BuildStageStaticKey(info, key);
	return key;
}

ShaderPixelInputInfo Pixel(bool alias) {
	ShaderPixelInputInfo pixel {};
	pixel.input_num                  = 2;
	pixel.interpolator_settings[0]   = 0x0u;
	pixel.interpolator_settings[1]   = alias ? 0x400u : 0x1u;
	pixel.ps_perspective_center_vgpr = 0;
	pixel.target_output_mode[0]      = 9;
	return pixel;
}

struct Stage {
	std::vector<uint32_t> spirv;
	IR::Bindings          bindings;
	std::string           refusal;
	bool                  accepted = false;
};

Stage Compile(std::span<const uint32_t> code, uint64_t hash, const ShaderVertexInputInfo* vertex,
              const ShaderPixelInputInfo* pixel) {
	const std::vector<uint32_t> user(16, 0u);
	Recompiler::CompileOptions  options;
	options.stage            = vertex != nullptr ? ShaderType::Vertex : ShaderType::Pixel;
	options.dump_ir          = false;
	options.user_data        = user;
	options.shader_hash      = hash;
	options.generic_graphics = true;
	if (vertex != nullptr) {
		options.wave_size         = vertex->wave_size;
		options.user_data_base    = 8;
		options.input_info.vertex = vertex;
	} else {
		options.wave_size        = pixel->wave_size;
		options.input_info.pixel = pixel;
	}
	Stage       result;
	const auto  source     = Recompiler::PrepareShaderSource(code, options);
	auto        translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto  plan       = IR::ExtractResourcePlan(translated.program);
	IR::ResourceSpecialization shape;
	const char* reason = nullptr;
	result.accepted    = IR::GenericGraphicsShape(plan, shape, &reason);
	result.refusal     = reason != nullptr ? reason : "";
	if (result.accepted) {
		auto compiled   = Recompiler::CompileProgram(std::move(translated), options, shape, 0);
		result.spirv    = std::move(compiled.spirv);
		result.bindings = compiled.program.bindings;
	}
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

void CheckModule(const Stage& stage, const std::string& label, uint32_t draw_words) {
	Check(stage.accepted, label + ": the generic form is accepted: " + stage.refusal);
	if (!stage.accepted) return;
	Check(stage.bindings.draw_word_count == draw_words,
	      label + ": the module reads " + std::to_string(draw_words) + " draw word(s), it reads " +
	          std::to_string(stage.bindings.draw_word_count));
	Check(stage.bindings.DrawWordDword() == stage.bindings.ClipPlaneDword() + stage.bindings.clip_plane_dwords &&
	          stage.bindings.ShaderDataDwords() == stage.bindings.DrawWordDword() + stage.bindings.draw_word_count,
	      label + ": the draw words close the shader data of the stage");
	bool       valid    = false;
	const auto messages = Validate(stage.spirv, valid);
	Check(valid, label + ": the module validates with the uniform buffer standard and scalar block layouts: " + messages);
	std::printf("%s: %s: %u draw word(s), module of %zu words\n", g_name, label.c_str(), stage.bindings.draw_word_count,
	            stage.spirv.size());
}

void PixelKeys() {
	auto first = Pixel(false);
	auto last  = first;
	auto rect  = first;
	last.parameter_mode = ShaderPixelParameterMode::LastVertex;
	rect.parameter_mode = ShaderPixelParameterMode::Rectangle;
	Check(Key(first) == Key(last) && Key(first) == Key(rect),
	      "first vertex, last vertex and rectangle parameters share one key when no input aliases another");
	auto alias      = Pixel(true);
	auto alias_last = alias;
	auto alias_rect = alias;
	alias_last.parameter_mode = ShaderPixelParameterMode::LastVertex;
	alias_rect.parameter_mode = ShaderPixelParameterMode::Rectangle;
	Check(ShaderPixelParameterAliasing(alias) && !ShaderPixelParameterAliasing(first),
	      "a flat and a smooth input on one location alias, inputs on two locations do not");
	Check(Key(alias) == Key(alias_last) && Key(alias) != Key(alias_rect),
	      "the rectangle mode keeps its own key only for a header whose inputs alias");
	auto swapped                     = first;
	swapped.target_export_mapping[0] = {.packed = SwappedMapping};
	Check(Key(first) == Key(swapped), "the component order of an export is data");
	auto blended                     = first;
	blended.alpha_blend_source       = ShaderAlphaBlendSource::SourceAlpha;
	auto blended_swapped             = blended;
	blended_swapped.target_export_mapping[0] = {.packed = SwappedMapping};
	Check(Key(blended) != Key(blended_swapped), "the export order stays in the key of a source-alpha remap");
	auto integer             = first;
	integer.target_uint_mask = 1u;
	Check(Key(first) != Key(integer), "an integer export keeps its own key");
	auto dual                 = first;
	dual.dual_source_blending = true;
	Check(Key(first) != Key(dual), "a dual-source export keeps its own key");
}

void VertexKeys() {
	ShaderVertexInputInfo direct {};
	auto                  indirect = direct;
	indirect.indirect_draw         = true;
	Check(Key(direct) == Key(indirect), "a vertex stage has one key for direct and indirect draws");
	ShaderVertexInputInfo mesh {};
	mesh.logical_stage          = ShaderType::Mesh;
	mesh.mesh.threads_num[0]    = 64;
	mesh.mesh.primitives_per_group = 1;
	auto mesh_indirect          = mesh;
	mesh_indirect.indirect_draw = true;
	Check(Key(mesh) != Key(mesh_indirect), "a mesh stage keeps its task payload in the key");
}

void Words() {
	auto pixel = Pixel(false);
	pixel.parameter_mode           = ShaderPixelParameterMode::LastVertex;
	pixel.target_export_mapping[0] = {.packed = SwappedMapping};
	pixel.target_export_mapping[3] = {.packed = SwappedMapping};
	ShaderVertexInputInfo vertex {};
	vertex.indirect_draw = true;
	const auto words     = ShaderDrawWords::Of(&pixel, &vertex);
	Check((words[ShaderDrawWords::Flags] & 0xffu) == (ShaderDrawWords::LastVertex | ShaderDrawWords::Indirect),
	      "the flags word holds the last vertex and indirect bits");
	Check(((words[ShaderDrawWords::MappingWord(0)] >> ShaderDrawWords::MappingShift(0)) & 0xffu) == SwappedMapping &&
	          ((words[ShaderDrawWords::MappingWord(3)] >> ShaderDrawWords::MappingShift(3)) & 0xffu) == SwappedMapping &&
	          ((words[ShaderDrawWords::MappingWord(1)] >> ShaderDrawWords::MappingShift(1)) & 0xffu) ==
	              Prospero::ColorComponentMapping::kIdentity,
	      "each export order sits in its own byte after the flags");
	pixel.parameter_mode = ShaderPixelParameterMode::Rectangle;
	vertex.logical_stage = ShaderType::Mesh;
	Check((ShaderDrawWords::Of(&pixel, &vertex)[ShaderDrawWords::Flags] & 0xffu) == 0u,
	      "rectangles read the first vertex and a mesh stage has no indirect bit");
}

void Modules() {
	auto first = Pixel(true);
	auto last  = first;
	last.parameter_mode = ShaderPixelParameterMode::LastVertex;
	auto swapped                     = first;
	swapped.target_export_mapping[0] = {.packed = SwappedMapping};
	const auto first_stage   = Compile(AliasPixel, 0xd3a1u, nullptr, &first);
	const auto last_stage    = Compile(AliasPixel, 0xd3a1u, nullptr, &last);
	const auto swapped_stage = Compile(AliasPixel, 0xd3a1u, nullptr, &swapped);
	CheckModule(first_stage, "pixel flat input read per vertex", 1u);
	Check(!first_stage.spirv.empty() && first_stage.spirv == last_stage.spirv && first_stage.spirv == swapped_stage.spirv,
	      "the pixel module is the same for the first and last provoking vertex and for two export orders");

	ShaderVertexInputInfo direct {};
	auto                  indirect = direct;
	indirect.indirect_draw         = true;
	const auto direct_stage   = Compile(SampleVertex, 0xd3a2u, &direct, nullptr);
	const auto indirect_stage = Compile(SampleVertex, 0xd3a2u, &indirect, nullptr);
	CheckModule(direct_stage, "vertex index", 1u);
	Check(!direct_stage.spirv.empty() && direct_stage.spirv == indirect_stage.spirv,
	      "the vertex module is the same for direct and indirect draws");
}

void Layout() {
	IR::Bindings layout;
	layout.memory_offset_dword = 2;
	layout.clip_plane_dwords   = 4;
	layout.draw_word_count     = 2;
	Check(layout.DrawWordDword() == 6u && layout.ShaderDataDwords() == 8u,
	      "draw words follow the clip planes in the shader data");
}

}

int main() {
	try {
		ShaderInit();
		PixelKeys();
		VertexKeys();
		Words();
		Layout();
		Modules();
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
