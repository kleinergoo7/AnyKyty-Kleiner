#include "graphics/shader/shader.h"

#include "common/assert.h"

namespace Libs::Graphics {

namespace {

constexpr uint32_t PsInputOffsetMask = 0x0000001fu;
constexpr uint32_t PsInputFlatShade  = 0x00000400u;

}

uint32_t ShaderPixelExportTarget(uint32_t shader_mask, uint32_t export_index) {
	for (uint32_t target = 0; target < 8u; target++) {
		if (((shader_mask >> (target * 4u)) & 0xfu) == 0u) {
			continue;
		}
		if (export_index == 0u) {
			return target;
		}
		export_index--;
	}
	return UINT32_MAX;
}

#if defined(ANYPS5_KYTY)
uint32_t ShaderPixelPackedBlendSlots(const ShaderPixelInputInfo& info) {
	uint32_t slots = 0;
	for (uint32_t export_index = 0; export_index < 8u; export_index++) {
		if ((info.target_packed_blend_mask & (1u << export_index)) == 0u) continue;
		const auto slot = ShaderPixelExportTarget(info.target_shader_mask, export_index);
		EXIT_IF(slot >= 8u);
		slots |= 1u << slot;
	}
	return slots;
}
#endif

uint32_t ShaderPixelParameterMappedLocation(const ShaderPixelInputInfo& info, uint32_t input) {
	return input < info.input_num ? info.interpolator_settings[input] & PsInputOffsetMask : input;
}

uint32_t ShaderPixelParameterLocation(const ShaderPixelInputInfo& info,
                                      std::span<const uint32_t> active_inputs, uint32_t input) {
	if (info.parameter_mode != ShaderPixelParameterMode::Rectangle) {
		return ShaderPixelParameterMappedLocation(info, input);
	}
	std::array<bool, 32> used_locations {};
	for (const auto active_input: active_inputs) {
		used_locations[ShaderPixelParameterMappedLocation(info, active_input)] = true;
	}
	std::array<uint32_t, 64> group_locations;
	group_locations.fill(UINT32_MAX);
	for (const auto active_input: active_inputs) {
		const auto mapped = ShaderPixelParameterMappedLocation(info, active_input);
		const auto group  = mapped * 2u + ShaderPixelParameterIsFlat(info, active_input);
		auto&      location = group_locations[group];
		if (location == UINT32_MAX) {
			location = mapped;
			if (group_locations[group ^ 1u] != UINT32_MAX) {
				location = 0;
				while (location < used_locations.size() && used_locations[location]) {
					location++;
				}
				EXIT_NOT_IMPLEMENTED(location >= used_locations.size());
			}
			used_locations[location] = true;
		}

		if (active_input == input) {
			return location;
		}
	}
	return ShaderPixelParameterMappedLocation(info, input);
}

bool ShaderPixelParameterIsFlat(const ShaderPixelInputInfo& info, uint32_t input) {
	return input < info.input_num && (info.interpolator_settings[input] & PsInputFlatShade) != 0 &&
	       !ShaderPixelParameterIsCustom(info, input);
}

bool ShaderPixelParameterIsCustom(const ShaderPixelInputInfo& info, uint32_t input) {
	return input < 32u && (info.custom_interpolation_mask & (1u << input)) != 0;
}

bool ShaderPixelParameterAliasing(const ShaderPixelInputInfo& info) {
	for (uint32_t input = 0; input < info.input_num; input++) {
		for (uint32_t alias = input + 1u; alias < info.input_num; alias++) {
			if (ShaderPixelParameterMappedLocation(info, input) == ShaderPixelParameterMappedLocation(info, alias) &&
			    ShaderPixelParameterIsFlat(info, input) != ShaderPixelParameterIsFlat(info, alias)) {
				return true;
			}
		}
	}
	return false;
}

ShaderPixelParameterMode ShaderPixelParameterKeyMode(const ShaderPixelInputInfo& info) {
	return info.parameter_mode == ShaderPixelParameterMode::Rectangle && ShaderPixelParameterAliasing(info)
	           ? ShaderPixelParameterMode::Rectangle
	           : ShaderPixelParameterMode::FirstVertex;
}

bool ShaderPixelExportMappingIsData(const ShaderPixelInputInfo& info, uint32_t export_index) {
	return export_index < info.target_export_mapping.size() &&
	       (info.target_packed_unorm_mask & (1u << export_index)) == 0u &&
	       info.alpha_blend_source == ShaderAlphaBlendSource::None;
}

std::array<uint32_t, ShaderDrawWords::Max> ShaderDrawWords::Of(const ShaderPixelInputInfo*  pixel,
                                                               const ShaderVertexInputInfo* vertex) {
	std::array<uint32_t, Max> words {};
	if (pixel != nullptr) {
		if (pixel->parameter_mode == ShaderPixelParameterMode::LastVertex) words[Flags] |= LastVertex;
		for (uint32_t index = 0; index < pixel->target_export_mapping.size(); index++) {
			const auto mapping = ShaderPixelExportMappingIsData(*pixel, index)
			                         ? pixel->target_export_mapping[index]
			                         : Prospero::ColorComponentMapping {};
			words[MappingWord(index)] |= uint32_t {mapping.packed} << MappingShift(index);
		}
	}
	if (vertex != nullptr && vertex->logical_stage == ShaderType::Vertex && vertex->indirect_draw) {
		words[Flags] |= Indirect;
	}
	return words;
}

}
