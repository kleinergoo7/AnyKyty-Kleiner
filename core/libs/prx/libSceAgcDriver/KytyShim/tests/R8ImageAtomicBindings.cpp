#include "graphics/host_gpu/graphicContext.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"

#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/spirv.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;

constexpr const char* Name     = "kyty_shim_r8_image_atomic_bindings";
constexpr uint32_t    WaveSize = 64u;

void Require(bool condition, const std::string& message) {
	if (condition) return;
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, message.c_str());
	std::exit(1);
}

uint32_t g_failures = 0;

bool Check(bool condition, const std::string& message) {
	if (condition) return true;
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, message.c_str());
	g_failures++;
	return false;
}

bool ValidateSpirv(const std::vector<uint32_t>& words, const std::string& what) {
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
	return Check(tools.Validate(words.data(), words.size(), validator),
	             what + ": spirv-val refuses the SPIR-V:\n" + messages);
}

struct MixedCase {
	const char*           name;
	std::vector<uint32_t> code;
	uint32_t              plain_sgpr;
	uint32_t              atomic_sgpr;
};

const std::array<MixedCase, 2> Cases {{
    {"plain store before the 8-bit atomic",
     {0x2c020083u, 0x7e040280u, 0x36060087u, 0xf0200108u, 0x00000301u, 0xd51a0004u, 0x00010303u, 0xf0640108u,
      0x00020401u, 0xbf810000u},
     0u, 8u},
    {"8-bit atomic before the plain store",
     {0x2c020083u, 0x7e040280u, 0x36060087u, 0xd51a0004u, 0x00010303u, 0xf0640108u, 0x00000401u, 0xf0200108u,
      0x00020301u, 0xbf810000u},
     8u, 0u},
}};

std::array<uint32_t, 8> R8Descriptor(uint32_t address_word) {
	return {address_word, (5u << 20u) | (3u << 30u), 1u, 0xfacu | (9u << 28u), 0u, 0u, 0u, 0u};
}

struct SpirvImages {
	uint32_t                               texel_pointers           = 0;
	uint32_t                               texel_pointers_not_r32ui = 0;
	std::unordered_map<uint32_t, uint32_t> binding_formats;
};

SpirvImages InspectImages(const std::vector<uint32_t>& words) {
	struct ImageTypeInfo {
		uint32_t sampled = 0;
		uint32_t format  = 0;
	};
	std::unordered_map<uint32_t, ImageTypeInfo> image_types;
	std::unordered_map<uint32_t, uint32_t>      pointee;
	std::unordered_map<uint32_t, uint32_t>      element;
	std::unordered_map<uint32_t, uint32_t>      value_type;
	std::unordered_map<uint32_t, uint32_t>      bindings;
	std::vector<uint32_t>                       texel_images;
	for (size_t offset = 5; offset < words.size();) {
		const auto count  = words[offset] >> 16u;
		const auto opcode = static_cast<spv::Op>(words[offset] & 0xffffu);
		Require(count != 0 && offset + count <= words.size(), "the SPIR-V stream is truncated");
		const auto* op = words.data() + offset;
		switch (opcode) {
			case spv::OpTypeImage: image_types[op[1]] = {op[7], op[8]}; break;
			case spv::OpTypeArray:
			case spv::OpTypeRuntimeArray: element[op[1]] = op[2]; break;
			case spv::OpTypePointer: pointee[op[1]] = op[3]; break;
			case spv::OpVariable:
			case spv::OpAccessChain:
			case spv::OpInBoundsAccessChain: value_type[op[2]] = op[1]; break;
			case spv::OpImageTexelPointer: texel_images.push_back(op[3]); break;
			case spv::OpDecorate:
				if (count == 4 && op[2] == spv::DecorationBinding) bindings[op[1]] = op[3];
				break;
			default: break;
		}
		offset += count;
	}
	const auto image_format = [&](uint32_t value) {
		auto type = value_type.contains(value) ? value_type[value] : 0u;
		type      = pointee.contains(type) ? pointee[type] : 0u;
		while (element.contains(type)) type = element[type];
		const auto found = image_types.find(type);
		return found == image_types.end() ? UINT32_MAX : found->second.format;
	};
	SpirvImages result;
	for (const auto& [variable, binding]: bindings) {
		const auto format = image_format(variable);
		if (format != UINT32_MAX) result.binding_formats[binding] = format;
	}
	for (const auto image: texel_images) {
		result.texel_pointers++;
		result.texel_pointers_not_r32ui += image_format(image) != spv::ImageFormatR32ui ? 1u : 0u;
	}
	return result;
}

void CheckMixedCase(const MixedCase& test) {
	const std::string what = test.name;

	ShaderComputeInputInfo compute {};
	compute.threads_num[0]     = WaveSize;
	compute.threads_num[1]     = 1u;
	compute.threads_num[2]     = 1u;
	compute.wave_size          = WaveSize;
	compute.host_subgroup_size = WaveSize;
	compute.thread_ids_num     = 1;

	std::array<uint32_t, 16> user_data {};
	std::ranges::copy(R8Descriptor(0x1000u), user_data.begin() + test.plain_sgpr);
	std::ranges::copy(R8Descriptor(0x2000u), user_data.begin() + test.atomic_sgpr);

	Recompiler::Spirv::Profile profile = Recompiler::Spirv::DefaultProfile;
	Recompiler::CompileOptions options {};
	options.stage              = ShaderType::Compute;
	options.wave_size          = WaveSize;
	options.user_data_base     = 0u;
	options.user_data          = user_data;
	options.shader_hash        = 0x5288a7000000ull + test.plain_sgpr;
	options.profile            = &profile;
	options.input_info.compute = &compute;

	const auto                       source     = Recompiler::PrepareShaderSource(test.code, options);
	auto                             translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto                       plan       = Recompiler::IR::ExtractResourcePlan(translated.program);
	const Recompiler::IR::SrtRuntime runtime {.user_data = user_data};
	Recompiler::IR::ResourceSnapshot       snapshot;
	Recompiler::IR::ResourceSpecialization specialization;
	Require(Recompiler::IR::MaterializeResources(plan, runtime, snapshot, specialization),
	        what + ": the resources were not materialized");
	auto compiled = Recompiler::CompileProgram(std::move(translated), options, specialization, 0u);

	const auto& images = compiled.program.info.images;
	const auto  narrow =
	    std::ranges::find_if(images, [](const auto& image) { return Recompiler::IR::NarrowImageAtomic(image); });
	Require(narrow != images.end(), what + ": the atomic image was not specialized as an 8-bit atomic");
	const auto narrow_kind = Recompiler::IR::DescriptorBindingForImage(*narrow);
	Require(narrow_kind.has_value(), what + ": the 8-bit atomic image has no descriptor binding");
	const bool valid = ValidateSpirv(compiled.spirv, what);

	const auto spirv  = InspectImages(compiled.spirv);
	const auto format = [&](Recompiler::IR::DescriptorBindingKind kind) {
		const auto found = spirv.binding_formats.find(Recompiler::IR::NativeBinding(ShaderType::Compute, kind));
		return found == spirv.binding_formats.end() ? UINT32_MAX : found->second;
	};
	auto wide              = *narrow;
	wide.conversion_format = Prospero::BufferFormat::kInvalid;
	bool bound = Check(narrow_kind == Recompiler::IR::DescriptorBindingForImage(wide),
	                   what + ": the 8-bit atomic image is not bound like a 32-bit atomic image");
	bool typed = Check(format(*narrow_kind) == spv::ImageFormatR32ui,
	                   what + ": the 8-bit atomic image binding is declared with format " +
	                       std::to_string(format(*narrow_kind)) + ", not R32ui");
	typed &= Check(spirv.texel_pointers != 0u, what + ": the atomic has no image texel pointer");
	typed &= Check(spirv.texel_pointers_not_r32ui == 0u,
	               what + ": " + std::to_string(spirv.texel_pointers_not_r32ui) +
	                   " image texel pointers use an image that is not declared R32ui");
	uint32_t plain_uint = 0;
	for (const auto& image: images) {
		if (image.atomic || image.resource_class != Recompiler::IR::ImageResourceClass::Storage ||
		    image.numeric_class != Prospero::TextureNumericClass::Uint || image.dimension != narrow->dimension) {
			continue;
		}
		plain_uint++;
		const auto plain_kind = Recompiler::IR::DescriptorBindingForImage(image);
		Require(plain_kind.has_value(), what + ": a plain uint storage image has no descriptor binding");
		bound &= Check(narrow_kind != plain_kind,
		               what + ": the 8-bit atomic image shares descriptor binding " +
		                   std::to_string(static_cast<uint32_t>(*narrow_kind)) +
		                   " with a plain uint storage image of the same dimension");
		typed &= Check(format(*plain_kind) == spv::ImageFormatUnknown,
		               what + ": the plain uint storage image binding " +
		                   std::to_string(static_cast<uint32_t>(*plain_kind)) + " is declared with format " +
		                   std::to_string(format(*plain_kind)) + ", not the unknown format of its view");
	}
	Require(plain_uint != 0u, what + ": the plain store has no uint storage image of the atomic's dimension");
	if (valid && bound && typed) {
		std::printf("%s: %s: atomic binding %u apart from %u plain uint storage images, %u texel pointers on R32ui, "
		            "SPIR-V valid\n",
		            Name, test.name, static_cast<uint32_t>(*narrow_kind), plain_uint, spirv.texel_pointers);
	}
}

}

int main() {
	for (const auto& test: Cases) CheckMixedCase(test);
	if (g_failures != 0u) {
		std::fprintf(stderr, "%s: FAILED: %u checks\n", Name, g_failures);
		return 1;
	}
	std::printf("%s: ok\n", Name);
	return 0;
}
