#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"

#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/spirv.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;

constexpr const char* Name = "kyty_shim_mesh_viewport_output";

// exp pos1.z carries the guest viewport when pa_cl_vs_out_cntl bits 21 and 19
// are set. Bit 21 makes pos1 component 2 the first auxiliary vector.
constexpr std::array<uint32_t, 22> MeshViewportProgram {
    0xbefc03ffu, 0x00001003u, 0xbf900009u, 0x7e0202f3u, 0x7e0402f3u, 0x7e060280u, 0x7e0802f2u,
    0x7e0c02ffu, 0x40400000u, 0x7d840a81u, 0x02020d01u, 0x7d840a82u, 0x02040d02u, 0x7e0e02ffu,
    0x00200400u, 0xf80000cfu, 0x04030201u, 0xf80000d4u, 0x00080000u, 0xf8000941u, 0x00000007u,
    0xbf810000u,
};

constexpr uint32_t MaxVertices   = 64u;
constexpr uint32_t MaxPrimitives = 1u;

void Require(bool condition, const std::string& message) {
	if (condition) return;
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, message.c_str());
	std::exit(1);
}

struct Inst {
	spv::Op               op;
	std::vector<uint32_t> words;
};

std::vector<Inst> Parse(std::span<const uint32_t> words) {
	std::vector<Inst> out;
	for (size_t at = 5; at < words.size();) {
		const uint32_t count = words[at] >> spv::WordCountShift;
		Require(count != 0u && at + count <= words.size(), "truncated SPIR-V instruction");
		out.push_back({static_cast<spv::Op>(words[at] & spv::OpCodeMask),
		               std::vector<uint32_t>(words.begin() + at, words.begin() + at + count)});
		at += count;
	}
	return out;
}

std::vector<uint32_t> CompileMesh(bool with_viewport, bool mesh_as_compute,
                                  uint32_t host_subgroup_size) {
	std::vector<uint32_t> code(MeshViewportProgram.begin(), MeshViewportProgram.end());

	ShaderVertexInputInfo vertex {};
	vertex.logical_stage              = ShaderType::Mesh;
	vertex.wave_size                  = 64u;
	vertex.pa_cl_vs_out_cntl          = with_viewport ? ((1u << 21u) | (1u << 19u)) : 0u;
	vertex.mesh.threads_num[0]        = 64u;
	vertex.mesh.threads_num[1]        = 1u;
	vertex.mesh.threads_num[2]        = 1u;
	vertex.mesh.host_subgroup_size    = host_subgroup_size;
	vertex.mesh.vertices_per_group    = 3u;
	vertex.mesh.primitives_per_group  = MaxPrimitives;
	vertex.mesh.max_vertices          = MaxVertices;
	vertex.mesh.max_primitives        = MaxPrimitives;
	vertex.mesh.input_primitive       = static_cast<uint32_t>(Prospero::PrimitiveType::kTriList);
	vertex.mesh.output_primitive_size = 3u;
	vertex.mesh.provoking_vertex      = 2u;
	vertex.mesh.fast_launch           = false;

	Recompiler::Spirv::Profile profile {};
	profile.mesh_as_compute    = mesh_as_compute;
	profile.host_subgroup_size = host_subgroup_size;
	std::array<uint32_t, 2> user_data {};
	Recompiler::CompileOptions options {};
	options.stage             = ShaderType::Mesh;
	options.wave_size         = 64u;
	options.user_data_base    = 8u;
	options.user_data         = user_data;
	options.shader_hash       = 0x7669706f72740000ull;
	options.profile           = &profile;
	options.input_info.vertex = &vertex;

	const auto                       source = Recompiler::PrepareShaderSource(code, options);
	auto                             translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto                       plan       = Recompiler::IR::ExtractResourcePlan(translated.program);
	const Recompiler::IR::SrtRuntime runtime {};
	Recompiler::IR::ResourceSnapshot       snapshot;
	Recompiler::IR::ResourceSpecialization specialization;
	Require(Recompiler::IR::MaterializeResources(plan, runtime, snapshot, specialization),
	        "failed to materialize mesh resources");
	auto compiled = Recompiler::CompileProgram(std::move(translated), options, specialization,
	                                           Recompiler::IR::PushData::MeshDrawDwordCount);

	bool has_viewport = false;
	for (const auto& output: compiled.program.info.outputs) {
		has_viewport = has_viewport || output.kind == Recompiler::IR::StageOutputKind::ViewportIndex;
	}
	Require(has_viewport == with_viewport, "viewport output did not match the guest control bits");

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
	Require(tools.Validate(compiled.spirv.data(), compiled.spirv.size(), validator),
	        std::string("SPIR-V validation failed:\n") + messages);
	return compiled.spirv;
}

struct ViewportLayout {
	uint32_t entry_model                  = 0;
	uint32_t viewport_member_struct       = 0;
	uint32_t viewport_member_index        = std::numeric_limits<uint32_t>::max();
	bool     viewport_member_per_primitive = false;
	bool     viewport_struct_is_block     = false;
	bool     stored_to_viewport_member    = false;
	bool     standalone_viewport_output   = false;
	bool     viewport_count_specialized   = false;
	bool     has_dynamic_workgroup_viewport_load = false;
};

ViewportLayout Inspect(const std::vector<uint32_t>& words) {
	const auto     insts = Parse(words);
	ViewportLayout out;
	std::map<uint32_t, uint32_t> constants;
	std::map<uint32_t, uint32_t> spec_defaults;
	std::map<uint32_t, uint32_t> spec_ids;
	std::set<uint32_t>           u32_types;
	std::set<uint32_t>           block_structs;
	std::map<uint32_t, uint32_t> pointer_pointee;
	std::map<uint32_t, uint32_t> array_element;
	std::map<uint32_t, uint32_t> array_length;
	std::set<uint32_t>           u32_arrays_of_max_vertices;
	std::set<uint32_t>           per_primitive_arrays;
	std::set<uint32_t>           per_primitive_variables;
	std::set<uint32_t>           workgroup_viewport_variables;
	std::set<uint32_t>           viewport_member_chain_results;
	std::set<std::pair<uint32_t, uint32_t>> per_primitive_members;

	for (const auto& inst: insts) {
		const auto& w = inst.words;
		switch (inst.op) {
			case spv::OpEntryPoint:
				if (w.size() >= 2u) out.entry_model = w[1];
				break;
			case spv::OpConstant:
				if (w.size() == 4u) constants[w[2]] = w[3];
				break;
			case spv::OpSpecConstant:
				if (w.size() == 4u) spec_defaults[w[2]] = w[3];
				break;
			case spv::OpTypeInt:
				if (w.size() >= 3u && w[2] == 32u) u32_types.insert(w[1]);
				break;
			case spv::OpTypePointer:
				if (w.size() >= 4u) pointer_pointee[w[1]] = w[3];
				break;
			case spv::OpTypeArray:
				if (w.size() >= 4u) {
					array_element[w[1]] = w[2];
					array_length[w[1]]  = w[3];
					if (u32_types.contains(w[2]) && constants.contains(w[3]) &&
					    constants.at(w[3]) == MaxVertices) {
						u32_arrays_of_max_vertices.insert(w[1]);
					}
				}
				break;
			case spv::OpDecorate:
				if (w.size() >= 3u) {
					const auto decoration = static_cast<spv::Decoration>(w[2]);
					if (decoration == spv::DecorationBlock) {
						// Block has no operand after the decoration word.
						block_structs.insert(w[1]);
					} else if (w.size() >= 4u && decoration == spv::DecorationSpecId) {
						spec_ids[w[1]] = w[3];
					} else if (w.size() >= 4u && decoration == spv::DecorationBuiltIn &&
					           static_cast<spv::BuiltIn>(w[3]) == spv::BuiltInViewportIndex) {
						out.standalone_viewport_output = true;
					}
				}
				break;
			case spv::OpMemberDecorate:
				if (w.size() >= 4u) {
					const auto decoration = static_cast<spv::Decoration>(w[3]);
					if (w.size() >= 5u && decoration == spv::DecorationBuiltIn &&
					    static_cast<spv::BuiltIn>(w[4]) == spv::BuiltInViewportIndex) {
						out.viewport_member_struct = w[1];
						out.viewport_member_index  = w[2];
					} else if (decoration == spv::DecorationPerPrimitiveEXT) {
						// PerPrimitiveEXT has no operand after the decoration word. It
						// can be emitted before the BuiltIn decoration, so match later.
						per_primitive_members.emplace(w[1], w[2]);
					}
				}
				break;
			case spv::OpVariable:
				if (w.size() >= 4u) {
					const auto pointee = pointer_pointee.find(w[1]);
					const auto storage = static_cast<spv::StorageClass>(w[3]);
					if (pointee != pointer_pointee.end()) {
						if (storage == spv::StorageClassWorkgroup &&
						    u32_arrays_of_max_vertices.contains(pointee->second)) {
							workgroup_viewport_variables.insert(w[2]);
						}
						if (storage == spv::StorageClassOutput &&
						    per_primitive_arrays.contains(pointee->second)) {
							per_primitive_variables.insert(w[2]);
						}
					}
				}
				break;
			case spv::OpAccessChain:
				if (w.size() >= 5u) {
					if (w.size() >= 6u && per_primitive_variables.contains(w[3]) &&
					    constants.contains(w.back()) &&
					    constants.at(w.back()) == out.viewport_member_index) {
						viewport_member_chain_results.insert(w[2]);
					}
					if (workgroup_viewport_variables.contains(w[3]) &&
					    !constants.contains(w[4])) {
						out.has_dynamic_workgroup_viewport_load = true;
					}
				}
				break;
			case spv::OpStore:
				if (w.size() >= 2u && viewport_member_chain_results.contains(w[1])) {
					out.stored_to_viewport_member = true;
				}
				break;
			default: break;
		}
		// Per-primitive array types need their element/Block association resolved after
		// all decorations are known, so collect them in a second pass below.
	}

	for (const auto& inst: insts) {
		if (inst.op != spv::OpTypeArray || inst.words.size() < 4u) continue;
		const auto elem = array_element.find(inst.words[1]);
		const auto len  = array_length.find(inst.words[1]);
		if (elem == array_element.end() || len == array_length.end()) continue;
		if (elem->second == out.viewport_member_struct && constants.contains(len->second) &&
		    constants.at(len->second) == MaxPrimitives) {
			per_primitive_arrays.insert(inst.words[1]);
		}
	}
	// Re-scan variables and chains now that the per-primitive array is known.
	for (const auto& inst: insts) {
		if (inst.op == spv::OpVariable && inst.words.size() >= 4u &&
		    static_cast<spv::StorageClass>(inst.words[3]) == spv::StorageClassOutput) {
			const auto pointee = pointer_pointee.find(inst.words[1]);
			if (pointee != pointer_pointee.end() && per_primitive_arrays.contains(pointee->second)) {
				per_primitive_variables.insert(inst.words[2]);
			}
		}
	}
	for (const auto& inst: insts) {
		if (inst.op == spv::OpAccessChain && inst.words.size() >= 6u &&
		    per_primitive_variables.contains(inst.words[3]) && constants.contains(inst.words.back()) &&
		    constants.at(inst.words.back()) == out.viewport_member_index) {
			viewport_member_chain_results.insert(inst.words[2]);
		}
		if (inst.op == spv::OpStore && inst.words.size() >= 2u &&
		    viewport_member_chain_results.contains(inst.words[1])) {
			out.stored_to_viewport_member = true;
		}
	}
	for (const auto& [id, spec_id]: spec_ids) {
		if (spec_id == Recompiler::Spirv::MeshViewportCountSpecId &&
		    spec_defaults.contains(id) &&
		    spec_defaults.at(id) == Recompiler::Spirv::MeshViewportCountDefault) {
			out.viewport_count_specialized = true;
		}
	}
	out.viewport_struct_is_block = block_structs.contains(out.viewport_member_struct);
	out.viewport_member_per_primitive =
	    per_primitive_members.contains({out.viewport_member_struct, out.viewport_member_index});
	return out;
}

void VerifyNative(uint32_t host_subgroup_size) {
	const auto words  = CompileMesh(true, false, host_subgroup_size);
	const auto layout = Inspect(words);
	Require(layout.entry_model == spv::ExecutionModelMeshEXT, "native mesh entry model mismatch");
	Require(layout.viewport_member_struct != 0u,
	        "mesh SPIR-V has no per-primitive Block member decorated BuiltInViewportIndex");
	Require(layout.viewport_member_per_primitive,
	        "ViewportIndex member is missing the PerPrimitiveEXT decoration");
	Require(layout.viewport_struct_is_block,
	        "ViewportIndex member is not inside a Block-decorated structure");
	Require(layout.stored_to_viewport_member,
	        "main does not store the clamped viewport to the per-primitive member");
	Require(!layout.standalone_viewport_output,
	        "mesh emitted a standalone Output variable for ViewportIndex");
	Require(layout.viewport_count_specialized,
	        "mesh SPIR-V has no active-viewport specialization constant with the expected default");
	Require(layout.has_dynamic_workgroup_viewport_load,
	        "mesh does not read the provoking vertex's stored viewport");

	const auto plain  = CompileMesh(false, false, host_subgroup_size);
	const auto no_vp  = Inspect(plain);
	Require(no_vp.viewport_member_struct == 0u && !no_vp.standalone_viewport_output &&
	            !no_vp.viewport_count_specialized,
	        "mesh without a viewport export emitted viewport output code");
}

void VerifyComputeFallback(uint32_t host_subgroup_size) {
	const auto words  = CompileMesh(true, true, host_subgroup_size);
	const auto layout = Inspect(words);
	Require(layout.entry_model == spv::ExecutionModelGLCompute, "compute fallback entry model mismatch");
	Require(!layout.standalone_viewport_output,
	        "GLCompute fallback emitted a BuiltInViewportIndex output");
	Require(layout.has_dynamic_workgroup_viewport_load,
	        "compute fallback did not read the provoking vertex's per-vertex viewport storage");
}

}  // namespace

int main() {
	for (const uint32_t subgroup: {32u, 64u}) {
		VerifyNative(subgroup);
		VerifyComputeFallback(subgroup);
	}
	std::printf("%s: ok\n", Name);
	return 0;
}
