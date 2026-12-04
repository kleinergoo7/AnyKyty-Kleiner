#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInstructions.h"
#include "graphics/shader/meshFallback.h"
#include "graphics/shader/recompiler/backend/spirv/SpirvBuilder.h"

#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace Libs::Graphics::ShaderRecompiler::Spirv::Emitter {
namespace {

uint32_t MeshArray(EmitterState& state, spv::StorageClass storage, uint32_t type, uint32_t count) {
	const auto array = state.builder.Type(spv::OpTypeArray, type, ConstantU32(state, count));
	return state.builder.DefineGlobalVariable(TypePointer(state, storage, array), storage);
}

uint32_t MeshElement(EmitterState& state, uint32_t variable, spv::StorageClass storage,
                     uint32_t type, uint32_t index) {
	const auto pointer = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpAccessChain, TypePointer(state, storage, type), pointer,
	                          variable, index);
	return pointer;
}

uint32_t MeshLoad(EmitterState& state, uint32_t variable, spv::StorageClass storage, uint32_t type,
                  uint32_t index) {
	const auto pointer = MeshElement(state, variable, storage, type, index);
	const auto value   = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpLoad, type, value, pointer);
	return value;
}

uint32_t MeshOutputType(EmitterState& state, IR::StageOutputKind kind) {
	switch (kind) {
		case IR::StageOutputKind::Layer:
		case IR::StageOutputKind::ViewportIndex: return TypeU32(state);
		case IR::StageOutputKind::ClipDistance:
		case IR::StageOutputKind::CullDistance: return TypeF32(state);
		case IR::StageOutputKind::Position:
		case IR::StageOutputKind::Parameter: return TypeF32Vector(state, 4);
		default: EXIT("unsupported mesh output kind=%u\n", static_cast<uint32_t>(kind));
	}
}

uint32_t MeshPrimitiveType(EmitterState& state) {
	const auto size = state.input_info.vertex->mesh.output_primitive_size;
	return size == 1u ? TypeU32(state) : TypeU32Vector(state, size);
}

constexpr uint32_t MeshViewportMember(bool has_layer) { return has_layer ? 2u : 1u; }

uint32_t MeshPerPrimitiveType(EmitterState& state, bool has_layer, bool has_viewport) {
	if (has_layer && has_viewport) {
		return state.builder.DecoratedType(
		    spv::OpTypeStruct,
		    {{spv::OpMemberDecorate, {0, spv::DecorationBuiltIn, spv::BuiltInCullPrimitiveEXT}},
		     {spv::OpMemberDecorate, {0, spv::DecorationPerPrimitiveEXT}},
		     {spv::OpMemberDecorate, {1, spv::DecorationBuiltIn, spv::BuiltInLayer}},
		     {spv::OpMemberDecorate, {1, spv::DecorationPerPrimitiveEXT}},
		     {spv::OpMemberDecorate, {2, spv::DecorationBuiltIn, spv::BuiltInViewportIndex}},
		     {spv::OpMemberDecorate, {2, spv::DecorationPerPrimitiveEXT}},
		     {spv::OpDecorate, {spv::DecorationBlock}}},
		    TypeBool(state), TypeU32(state), TypeU32(state));
	}
	if (has_layer) {
		return state.builder.DecoratedType(
		    spv::OpTypeStruct,
		    {{spv::OpMemberDecorate, {0, spv::DecorationBuiltIn, spv::BuiltInCullPrimitiveEXT}},
		     {spv::OpMemberDecorate, {0, spv::DecorationPerPrimitiveEXT}},
		     {spv::OpMemberDecorate, {1, spv::DecorationBuiltIn, spv::BuiltInLayer}},
		     {spv::OpMemberDecorate, {1, spv::DecorationPerPrimitiveEXT}},
		     {spv::OpDecorate, {spv::DecorationBlock}}},
		    TypeBool(state), TypeU32(state));
	}
	if (has_viewport) {
		return state.builder.DecoratedType(
		    spv::OpTypeStruct,
		    {{spv::OpMemberDecorate, {0, spv::DecorationBuiltIn, spv::BuiltInCullPrimitiveEXT}},
		     {spv::OpMemberDecorate, {0, spv::DecorationPerPrimitiveEXT}},
		     {spv::OpMemberDecorate, {1, spv::DecorationBuiltIn, spv::BuiltInViewportIndex}},
		     {spv::OpMemberDecorate, {1, spv::DecorationPerPrimitiveEXT}},
		     {spv::OpDecorate, {spv::DecorationBlock}}},
		    TypeBool(state), TypeU32(state));
	}
	return state.builder.DecoratedType(
	    spv::OpTypeStruct,
	    {{spv::OpMemberDecorate, {0, spv::DecorationBuiltIn, spv::BuiltInCullPrimitiveEXT}},
	     {spv::OpMemberDecorate, {0, spv::DecorationPerPrimitiveEXT}},
	     {spv::OpDecorate, {spv::DecorationBlock}}},
	    TypeBool(state));
}

uint32_t MeshPrimitiveMember(EmitterState& state, uint32_t type, uint32_t index, uint32_t member) {
	const auto pointer = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpAccessChain, TypePointer(state, spv::StorageClassOutput, type),
	                          pointer, state.mesh_per_primitive, index, ConstantU32(state, member));
	return pointer;
}

}

void DefineMeshOutputs(EmitterState& state, uint32_t clip_distance_count,
                       uint32_t cull_distance_count) {
	const auto& mesh      = state.input_info.vertex->mesh;
	const bool  has_layer = std::ranges::any_of(state.outputs, [](const OutputBinding& output) {
		return output.kind == IR::StageOutputKind::Layer;
	});
	const bool has_viewport = std::ranges::any_of(state.outputs, [](const OutputBinding& output) {
		return output.kind == IR::StageOutputKind::ViewportIndex;
	});
	if (has_viewport) {
		// The guest writes the viewport from its exporting lane. Keep one value per
		// guest vertex so both the native per-primitive path and the compute record
		// writer can resolve the provoking vertex instead of using a single last
		// writer. EmitLocalInvocationIndex maps host lanes to guest vertex indices,
		// including the +32 half on a wave32 host.
		state.viewport_index_variable =
		    MeshArray(state, spv::StorageClassWorkgroup, TypeU32(state), mesh.max_vertices);
		state.builder.AddName(state.viewport_index_variable, "mesh_viewport_index");
	}
	if (state.profile.mesh_as_compute) {
		// Compute fallback: the guest mesh function still stores its per-invocation
		// results in Private/Workgroup scratch. No mesh Output interface is defined
		// because GLCompute cannot carry Position/PrimitiveIndices builtins.
		for (auto& output: state.outputs) {
			if (output.kind == IR::StageOutputKind::ViewportIndex) {
				output.variable_id         = 0;
				output.mesh_data_variable  = state.viewport_index_variable;
				continue;
			}
			const auto type  = MeshOutputType(state, output.kind);
			const bool layer = output.kind == IR::StageOutputKind::Layer;
			output.variable_id = 0;
			output.mesh_data_variable = MeshArray(
			    state, layer ? spv::StorageClassWorkgroup : spv::StorageClassPrivate, type,
			    layer ? mesh.max_vertices : state.lane_count);
		}
		if (state.profile.mesh_lds_padding) {
			const auto allocation_length = state.builder.SpecConstant(
			    TypeU32(state), MeshAllocationLengthSpecId, MeshAllocationBaseDwords);
			const auto allocation_array =
			    state.builder.Type(spv::OpTypeArray, TypeU32(state), allocation_length);
			state.mesh_allocation = state.builder.DefineGlobalVariable(
			    TypePointer(state, spv::StorageClassWorkgroup, allocation_array),
			    spv::StorageClassWorkgroup);
		} else {
			state.mesh_allocation =
			    MeshArray(state, spv::StorageClassWorkgroup, TypeU32(state),
			              MeshAllocationBaseDwords);
		}
		state.mesh_primitive_data =
		    MeshArray(state, spv::StorageClassPrivate, TypeU32(state), state.lane_count);
		return;
	}
	const auto per_primitive = MeshPerPrimitiveType(state, has_layer, has_viewport);
	state.builder.AddName(per_primitive, "gl_MeshPerPrimitiveEXT");
	state.mesh_per_primitive =
	    MeshArray(state, spv::StorageClassOutput, per_primitive, mesh.max_primitives);
	state.builder.AddName(state.mesh_per_primitive, "gl_MeshPrimitivesEXT");
	for (auto& output: state.outputs) {
		if (output.kind == IR::StageOutputKind::ViewportIndex) {
			// ViewportIndex is a per-primitive builtin member of gl_MeshPrimitivesEXT;
			// no per-vertex Output array is legal for it in SPV_EXT_mesh_shader.
			output.variable_id        = 0;
			output.mesh_data_variable = state.viewport_index_variable;
			continue;
		}
		const auto type  = MeshOutputType(state, output.kind);
		const bool clip  = output.kind == IR::StageOutputKind::ClipDistance;
		const bool cull  = output.kind == IR::StageOutputKind::CullDistance;
		const bool layer = output.kind == IR::StageOutputKind::Layer;
		if (layer) {
			output.variable_id = state.mesh_per_primitive;
		} else {
			auto& variable = clip ? state.clip_distance_variable
			                 : cull ? state.cull_distance_variable : output.variable_id;
			if (variable == 0) {
				const auto element_type =
				    clip || cull
				        ? state.builder.Type(spv::OpTypeArray, type,
				                             ConstantU32(state, clip ? clip_distance_count
				                                                     : cull_distance_count))
				        : type;
				variable = MeshArray(state, spv::StorageClassOutput, element_type, mesh.max_vertices);
				state.interface_variables.push_back(variable);
				state.builder.AddName(variable, output.debug_name.c_str());
				if (output.kind == IR::StageOutputKind::Parameter) {
					state.builder.AddAnnotation(spv::OpDecorate, variable,
					                            spv::DecorationLocation, output.location);
				} else {
					const auto builtin = clip ? spv::BuiltInClipDistance
					                     : cull ? spv::BuiltInCullDistance
					                            : spv::BuiltInPosition;
					state.builder.AddAnnotation(spv::OpDecorate, variable, spv::DecorationBuiltIn,
					                            builtin);
				}
			}
			output.variable_id = variable;
		}
		output.mesh_data_variable =
		    MeshArray(state, layer ? spv::StorageClassWorkgroup : spv::StorageClassPrivate, type,
		              layer ? mesh.max_vertices : state.lane_count);
	}
	if (state.profile.mesh_lds_padding) {
		const auto allocation_length = state.builder.SpecConstant(
		    TypeU32(state), MeshAllocationLengthSpecId, MeshAllocationBaseDwords);
		const auto allocation_array =
		    state.builder.Type(spv::OpTypeArray, TypeU32(state), allocation_length);
		state.mesh_allocation = state.builder.DefineGlobalVariable(
		    TypePointer(state, spv::StorageClassWorkgroup, allocation_array), spv::StorageClassWorkgroup);
	} else {
		state.mesh_allocation = MeshArray(state, spv::StorageClassWorkgroup, TypeU32(state), MeshAllocationBaseDwords);
	}
	state.mesh_primitive_data =
	    MeshArray(state, spv::StorageClassPrivate, TypeU32(state), state.lane_count);
	state.mesh_primitives = MeshArray(state, spv::StorageClassOutput, MeshPrimitiveType(state),
	                                  mesh.max_primitives);
	state.interface_variables.push_back(state.mesh_primitives);
	state.interface_variables.push_back(state.mesh_per_primitive);
	constexpr spv::BuiltIn indices[] = {spv::BuiltInPrimitivePointIndicesEXT,
	                                    spv::BuiltInPrimitiveLineIndicesEXT,
	                                    spv::BuiltInPrimitiveTriangleIndicesEXT};
	state.builder.AddAnnotation(spv::OpDecorate, state.mesh_primitives, spv::DecorationBuiltIn,
	                            indices[mesh.output_primitive_size - 1u]);
}

uint32_t MeshOutputPointer(EmitterState& state, IR::StageOutputKind kind, uint32_t index) {
	const auto output = std::ranges::find_if(state.outputs, [=](const OutputBinding& binding) {
		return binding.kind == kind && binding.index == index;
	});
	if (output == state.outputs.end()) {
		EXIT("mesh export has no output binding: kind=%u index=%u\n", static_cast<uint32_t>(kind),
		     index);
	}
	const bool shared = kind == IR::StageOutputKind::Layer ||
	                    kind == IR::StageOutputKind::ViewportIndex;
	return MeshElement(
	    state, output->mesh_data_variable,
	    shared ? spv::StorageClassWorkgroup : spv::StorageClassPrivate, MeshOutputType(state, kind),
	    shared ? EmitLocalInvocationIndex(state) : ConstantU32(state, state.lane_half));
}

uint32_t MeshPrimitivePointer(EmitterState& state) {
	return MeshElement(state, state.mesh_primitive_data, spv::StorageClassPrivate, TypeU32(state),
	                   ConstantU32(state, state.lane_half));
}

void EmitMeshPerVertexStore(EmitterState& state, uint32_t variable, uint32_t value) {
	const auto index    = EmitLocalInvocationIndex(state);
	const auto in_range = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpULessThan, TypeBool(state), in_range, index,
	                          ConstantU32(state, state.input_info.vertex->mesh.max_vertices));
	EmitIfCondition(state, in_range, [&] {
		const auto pointer =
		    MeshElement(state, variable, spv::StorageClassWorkgroup, TypeU32(state), index);
		state.builder.AddFunction(spv::OpStore, pointer, value);
	});
}

void EmitMeshLayerStore(EmitterState& state, uint32_t layer) {
	const auto output = std::ranges::find_if(state.outputs, [](const OutputBinding& binding) {
		return binding.kind == IR::StageOutputKind::Layer;
	});
	if (output == state.outputs.end()) {
		EXIT("mesh export has no output binding: kind=%u index=0\n",
		     static_cast<uint32_t>(IR::StageOutputKind::Layer));
	}
	EmitMeshPerVertexStore(state, output->mesh_data_variable, layer);
}

void EmitMeshViewportStore(EmitterState& state, uint32_t viewport) {
	EXIT_IF(state.viewport_index_variable == 0);
	EmitMeshPerVertexStore(state, state.viewport_index_variable, viewport);
}

void EmitMeshAllocate(ValueEmitContext& ctx, const IR::Inst& inst) {
	auto&      state = ctx.state;
	const auto first = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpIEqual, TypeBool(state), first,
	                          EmitLocalInvocationIndex(state), ConstantU32(state, 0));
	EmitIfCondition(state, first, [&] {
		const auto allocation = ctx.Arg(inst, 0);
		for (uint32_t field = 0; field < 2; field++) {
			const auto value = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpBitFieldUExtract, TypeU32(state), value, allocation,
			                          ConstantU32(state, field * 12u),
			                          ConstantU32(state, field == 0 ? 10u : 11u));
			const auto pointer =
			    MeshElement(state, state.mesh_allocation, spv::StorageClassWorkgroup,
			                TypeU32(state), ConstantU32(state, field));
			state.builder.AddFunction(spv::OpStore, pointer, value);
		}
	});
}

void EmitMeshComputeRecords(EmitterState& state) {
	using namespace Libs::Graphics::MeshFallback;
	const auto& mesh      = state.input_info.vertex->mesh;
	const auto  u32       = TypeU32(state);
	const auto  u64       = TypeU64(state);
	const auto  u32_ptr   = TypePointer(state, spv::StorageClassPhysicalStorageBuffer, u32);
	const auto  f32       = TypeF32(state);
	const auto  f32_ptr   = TypePointer(state, spv::StorageClassPhysicalStorageBuffer, f32);
	const auto  vec4      = TypeF32Vector(state, 4);

	uint32_t position_and_params = 0;
	uint32_t clip_distances      = 0;
	uint32_t cull_distances      = 0;
	for (const auto& output: state.outputs) {
		if (output.kind == IR::StageOutputKind::Position ||
		    output.kind == IR::StageOutputKind::Parameter) {
			position_and_params++;
		} else if (output.kind == IR::StageOutputKind::ClipDistance) {
			clip_distances = std::max(clip_distances, output.index + 1u);
		} else if (output.kind == IR::StageOutputKind::CullDistance) {
			cull_distances = std::max(cull_distances, output.index + 1u);
		}
	}
	const auto layout = MakeLayout(position_and_params, mesh.max_vertices, mesh.max_primitives,
		                           mesh.output_primitive_size, clip_distances, cull_distances);

	// The record address lives in the same PushConstant block as PushData, immediately
	// after its 32 dwords; one block keeps the module valid (VUID-06674) and the host
	// pushes it at RecordPushOffset.
	const auto load_push = [&](uint32_t member) {
		EXIT_IF(state.push_constant_variable == 0);
		const auto pointer = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpAccessChain, TypePointer(state, spv::StorageClassPushConstant, u32),
		                          pointer, state.push_constant_variable, ConstantU32(state, 0),
		                          ConstantU32(state, RecordPushOffset / sizeof(uint32_t) + member));
		const auto value = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpLoad, u32, value, pointer);
		return value;
	};
	const auto lo = load_push(0);
	const auto hi = load_push(1);
	const auto lo64 = Unary(state, spv::OpUConvert, u64, lo);
	const auto hi64 = Unary(state, spv::OpUConvert, u64, hi);
	const auto hi_shift = Binary(state, spv::OpShiftLeftLogical, u64, hi64, ConstantU64(state, 32));
	const auto address = Binary(state, spv::OpBitwiseOr, u64, lo64, hi_shift);

	const auto element_address = [&](uint32_t base, uint32_t index) {
		const auto wide = Unary(state, spv::OpUConvert, u64, index);
		const auto bytes = Binary(state, spv::OpShiftLeftLogical, u64, wide, ConstantU64(state, 2));
		return Binary(state, spv::OpIAdd, u64, base, bytes);
	};
	const auto load_word = [&](uint32_t base, uint32_t index) {
		const auto pointer = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpConvertUToPtr, u32_ptr, pointer,
		                          element_address(base, index));
		const auto value = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpLoad, u32, value, pointer, spv::MemoryAccessAlignedMask, 4u);
		return value;
	};

	// The pushed address points at the host-written control prefix; records start
	// immediately after it. The compute writer needs the group/instance split and
	// the layer/viewport bounds to linearize a (group, instance) pair.
	const auto control_address = Binary(state, spv::OpISub, u64, address,
	                                    ConstantU64(state, uint64_t {ControlWords} * 4u));
	const auto group_count = load_word(control_address, ConstantU32(state, CGroupCount));
	const auto max_layers = load_word(control_address, ConstantU32(state, CMaxLayers));
	const auto max_viewports = load_word(control_address, ConstantU32(state, CMaxViewports));
	const auto layer_base = load_word(control_address, ConstantU32(state, CLayerBase));
	const auto active_viewports = load_word(control_address, ConstantU32(state, CActiveViewports));
	const auto layered = load_word(control_address, ConstantU32(state, CLayered));
	const auto layer_window_valid = load_word(control_address, ConstantU32(state, CLayerWindowValid));
	// Non-layered draws ignore the guest Layer output entirely; only a layered
	// draw with a non-empty window may cull on an out-of-range layer.
	const auto is_layered = Binary(state, spv::OpINotEqual, TypeBool(state), layered,
	                               ConstantU32(state, 0));
	const auto is_window_valid = Binary(state, spv::OpINotEqual, TypeBool(state), layer_window_valid,
	                                    ConstantU32(state, 0));

	const auto group = EmitInputComponentU32(state, IR::StageInputKind::WorkgroupId, 0);
	const auto instance = EmitInputComponentU32(state, IR::StageInputKind::WorkgroupId, 1);
	// Records are linearized as instance * groups + group. The readback draw uses
	// firstInstance == record index, so gl_InstanceIndex identifies this block;
	// the guest's own instance index comes from workgroup.y plus firstInstance.
	const auto record = Binary(state, spv::OpIAdd, u32,
	                           Binary(state, spv::OpIMul, u32, instance, group_count), group);
	const auto record64 = Unary(state, spv::OpUConvert, u64, record);
	const auto word_offset = Binary(state, spv::OpIMul, u64, record64,
	                                ConstantU64(state, layout.block_words));
	const auto byte_offset = Binary(state, spv::OpShiftLeftLogical, u64, word_offset,
	                                ConstantU64(state, 2));
	const auto block_address = Binary(state, spv::OpIAdd, u64, address, byte_offset);

	const auto store_word = [&](uint32_t base, uint32_t index, uint32_t value) {
		const auto pointer = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpConvertUToPtr, u32_ptr, pointer,
		                          element_address(base, index));
		state.builder.AddFunction(spv::OpStore, pointer, value, spv::MemoryAccessAlignedMask, 4u);
	};
	const auto store_float = [&](uint32_t base, uint32_t index, uint32_t value) {
		const auto pointer = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpConvertUToPtr, f32_ptr, pointer,
		                          element_address(base, index));
		state.builder.AddFunction(spv::OpStore, pointer, value, spv::MemoryAccessAlignedMask, 4u);
	};

	const auto header_local = EmitLocalInvocationIndex(state);
	const auto raw_verts = MeshLoad(state, state.mesh_allocation, spv::StorageClassWorkgroup, u32,
	                                ConstantU32(state, 0));
	const auto raw_prims = MeshLoad(state, state.mesh_allocation, spv::StorageClassWorkgroup, u32,
	                                ConstantU32(state, 1));
	// Keep the native emitter's output-bounds fix in the fallback as well.
	const auto vertices = EmitUMin32(state, raw_verts, ConstantU32(state, mesh.max_vertices));
	const auto no_verts = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpIEqual, TypeBool(state), no_verts, vertices, ConstantU32(state, 0));
	const auto clamped_prims =
	    EmitUMin32(state, raw_prims, ConstantU32(state, mesh.max_primitives));
	const auto primitives = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpSelect, u32, primitives, no_verts, ConstantU32(state, 0),
	                          clamped_prims);
	const auto max_vertex = EmitBinaryU32(state, spv::OpISub, ConstantU32(state, mesh.max_vertices),
	                                      ConstantU32(state, 1u));

	const auto is_lane_zero = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpIEqual, TypeBool(state), is_lane_zero, header_local, ConstantU32(state, 0));
	EmitIfCondition(state, is_lane_zero, [&] {
		// The upstream output-bounds clamp is a safety net; flag it so the host can
		// report a mismatched guest capacity instead of silently truncating.
		const auto over_vertices = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpUGreaterThan, TypeBool(state), over_vertices, raw_verts,
		                          ConstantU32(state, layout.max_vertices));
		const auto over_primitives = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpUGreaterThan, TypeBool(state), over_primitives, raw_prims,
		                          ConstantU32(state, layout.max_primitives));
		const auto clamped = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpLogicalOr, TypeBool(state), clamped, over_vertices,
		                          over_primitives);
		const auto clamp_flag = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpSelect, u32, clamp_flag, clamped, ConstantU32(state, 1u),
		                          ConstantU32(state, 0u));
		store_word(block_address, ConstantU32(state, WClamped), clamp_flag);
		store_word(block_address, ConstantU32(state, WVertexCount), vertices);
		store_word(block_address, ConstantU32(state, WPrimitiveCount), primitives);
		store_word(block_address, ConstantU32(state, WMaxPrimitives),
		           ConstantU32(state, layout.max_primitives));
		store_word(block_address, ConstantU32(state, WCornerCount),
		           ConstantU32(state, layout.corners));
		store_word(block_address, ConstantU32(state, WVertexStride),
		           ConstantU32(state, layout.vertex_words));
		store_word(block_address, ConstantU32(state, WPrimitiveStride),
		           ConstantU32(state, PrimitiveStride));
		store_word(block_address, ConstantU32(state, WVertexBase),
		           ConstantU32(state, layout.vertex_base));
		store_word(block_address, ConstantU32(state, WPrimitiveBase),
		           ConstantU32(state, layout.primitive_base));
		store_word(block_address, ConstantU32(state, WBlockWords),
		           ConstantU32(state, layout.block_words));
		store_word(block_address, ConstantU32(state, WMaxVertices),
		           ConstantU32(state, layout.max_vertices));
		// Per-record VkDrawIndirectCommand in the spare header words of this block.
		// vertexCount is the actual generated vertex count, not the max-capacity
		// value; firstInstance is the linear record index (not the mesh group),
		// so multi-instance draws never alias a group's records.
		const auto draw_vertex_count = Binary(state, spv::OpIMul, u32, primitives,
		                                      ConstantU32(state, layout.corners));
		store_word(block_address, ConstantU32(state, WDrawVertexCount), draw_vertex_count);
		store_word(block_address, ConstantU32(state, WDrawInstanceCount), ConstantU32(state, 1u));
		store_word(block_address, ConstantU32(state, WDrawFirstVertex), ConstantU32(state, 0u));
		store_word(block_address, ConstantU32(state, WDrawFirstInstance), record);
	});

	// lane_count == 2 means one host lane executes two guest lanes (wave64 guest on a
	// wave32 host subgroup). Emit the record extraction once per half; otherwise guest
	// lanes 32..63 never reach the record buffer.
	for (uint32_t half = 0; half < state.lane_count; half++) {
		state.lane_half = half;
		const auto local = EmitLocalInvocationIndex(state);
	const auto below_vertices = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpULessThan, TypeBool(state), below_vertices, local, vertices);
	EmitIfCondition(state, below_vertices, [&] {
		const auto record_word = Binary(state, spv::OpIMul, u32, local,
		                                ConstantU32(state, layout.vertex_words));
		const auto record_index = Binary(state, spv::OpIAdd, u32, record_word,
		                                 ConstantU32(state, layout.vertex_base));
		uint32_t word = 0;
		for (const auto& output: state.outputs) {
			if (output.kind != IR::StageOutputKind::Position &&
			    output.kind != IR::StageOutputKind::Parameter) {
				continue;
			}
			const auto value = MeshLoad(state, output.mesh_data_variable, spv::StorageClassPrivate,
			                            vec4, ConstantU32(state, state.lane_half));
			for (uint32_t component = 0; component < 4u; component++) {
				const auto scalar = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpCompositeExtract, f32, scalar, value, component);
				const auto bits = Unary(state, spv::OpBitcast, u32, scalar);
				store_word(block_address, Binary(state, spv::OpIAdd, u32, record_index,
				                                 ConstantU32(state, word + component)), bits);
			}
			word += 4u;
		}
		const auto distance_base = Binary(state, spv::OpIAdd, u32, record_index,
		                                  ConstantU32(state, VertexDistanceBase(position_and_params)));
		for (const auto& output: state.outputs) {
			if (output.kind != IR::StageOutputKind::ClipDistance &&
			    output.kind != IR::StageOutputKind::CullDistance) {
				continue;
			}
			const auto scalar = MeshLoad(state, output.mesh_data_variable,
			                             spv::StorageClassPrivate, f32,
			                             ConstantU32(state, state.lane_half));
			const auto slot = output.kind == IR::StageOutputKind::ClipDistance
			                      ? output.index
			                      : clip_distances + output.index;
			store_float(block_address,
			            Binary(state, spv::OpIAdd, u32, distance_base, ConstantU32(state, slot)),
			            scalar);
		}
	});

	const auto below_primitives = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpULessThan, TypeBool(state), below_primitives, local, primitives);
	EmitIfCondition(state, below_primitives, [&] {
		const auto packed = MeshLoad(state, state.mesh_primitive_data, spv::StorageClassPrivate, u32,
		                             ConstantU32(state, state.lane_half));
		const auto null_bit =
		    EmitBinaryU32(state, spv::OpBitwiseAnd, packed, ConstantU32(state, 0x80000000u));
		const auto null_culled = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpINotEqual, TypeBool(state), null_culled, null_bit,
		                          ConstantU32(state, 0));
		const auto record_index = Binary(
		    state, spv::OpIAdd, u32,
		    Binary(state, spv::OpIMul, u32, local, ConstantU32(state, PrimitiveStride)),
		    ConstantU32(state, layout.primitive_base));
		uint32_t any_oob = 0;
		uint32_t indices[3] = {UnusedVertex, UnusedVertex, UnusedVertex};
		const auto corner_count = std::min<uint32_t>(layout.corners, 3u);
		for (uint32_t corner = 0; corner < corner_count; corner++) {
			const auto raw_idx = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpBitFieldUExtract, u32, raw_idx, packed,
			                          ConstantU32(state, corner * 10u), ConstantU32(state, 9));
			const auto oob = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpUGreaterThanEqual, TypeBool(state), oob, raw_idx,
			                          vertices);
			if (any_oob == 0) {
				any_oob = oob;
			} else {
				const auto merged = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpLogicalOr, TypeBool(state), merged, any_oob, oob);
				any_oob = merged;
			}
			indices[corner] = EmitUMin32(state, raw_idx, max_vertex);
		}
		// The guest layer is absolute; the host passes the intersection window
		// of all attachment views as [layer_base, layer_base + max_layers).
		// Resolve it before building the corner indices so an out-of-range layer
		// culls the primitive just like an OOB corner. Non-layered draws keep
		// the guest layer out of the cull bit and store zero instead.
		uint32_t layer = ConstantU32(state, 0);
		uint32_t layer_outside = 0;
		for (const auto& output: state.outputs) {
			if (output.kind == IR::StageOutputKind::Layer) {
				const auto provoking = indices[mesh.provoking_vertex % layout.corners];
				const auto bounded = EmitUMin32(state, provoking, max_vertex);
				const auto absolute = MeshLoad(state, output.mesh_data_variable, spv::StorageClassWorkgroup,
				                              u32, bounded);
				const auto at_or_above = Binary(state, spv::OpUGreaterThanEqual, TypeBool(state),
				                                 absolute, layer_base);
				const auto relative = Binary(state, spv::OpISub, u32, absolute, layer_base);
				const auto inside = Binary(state, spv::OpLogicalAnd, TypeBool(state), at_or_above,
				                           Binary(state, spv::OpULessThan, TypeBool(state),
				                                  relative, max_layers));
				const auto effective_inside = Binary(state, spv::OpLogicalAnd, TypeBool(state),
				    is_layered, Binary(state, spv::OpLogicalAnd, TypeBool(state), is_window_valid, inside));
				layer_outside = Binary(state, spv::OpLogicalAnd, TypeBool(state), is_layered,
				                       Unary(state, spv::OpLogicalNot, TypeBool(state), effective_inside));
				layer = Select(state, u32, effective_inside, relative, ConstantU32(state, 0));
				break;
			}
		}
		const auto culled = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpLogicalOr, TypeBool(state), culled,
		                          layer_outside != 0
		                              ? Binary(state, spv::OpLogicalOr, TypeBool(state), null_culled, layer_outside)
		                              : null_culled,
		                          any_oob);
		for (uint32_t corner = 0; corner < 3u; corner++) {
			uint32_t index = UnusedVertex;
			if (corner < layout.corners) {
				const auto selected = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpSelect, u32, selected, culled,
				                          ConstantU32(state, UnusedVertex), indices[corner]);
				index = selected;
			}
			store_word(block_address, Binary(state, spv::OpIAdd, u32, record_index,
			                                 ConstantU32(state, PrimitiveWord0 + corner)), index);
		}
		store_word(block_address,
		           Binary(state, spv::OpIAdd, u32, record_index, ConstantU32(state, PrimitiveLayer)),
		           layer);
		uint32_t viewport = ConstantU32(state, 0);
		if (state.viewport_index_variable != 0) {
			// The guest viewport is exported by the writing/provoking lane, not by the
			// last host half. Resolve it from the same per-vertex Workgroup array the
			// layer path uses, indexed by the primitive's provoking vertex. This relies
			// on the guest lane index matching the emitted vertex index, which is the
			// same mapping already assumed for Layer. If a future guest changes that
			// mapping, both need a lane-to-vertex translation here.
			const auto provoking = indices[mesh.provoking_vertex % layout.corners];
			const auto bounded   = EmitUMin32(state, provoking, max_vertex);
			const auto value =
			    MeshLoad(state, state.viewport_index_variable, spv::StorageClassWorkgroup, u32, bounded);
			const auto configured = EmitUMin32(state, active_viewports, max_viewports);
			const auto viewport_limit =
			    Binary(state, spv::OpISub, u32, configured, ConstantU32(state, 1u));
			viewport = EmitUMin32(state, value, viewport_limit);
		}
		store_word(block_address,
		           Binary(state, spv::OpIAdd, u32, record_index, ConstantU32(state, PrimitiveViewport)),
		           viewport);
		const auto flags = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpSelect, u32, flags, culled,
		                          ConstantU32(state, PrimitiveCulled), ConstantU32(state, 0));
		store_word(block_address, Binary(state, spv::OpIAdd, u32, record_index,
		                                 ConstantU32(state, PrimitiveFlags)), flags);
	});
	}
	state.lane_half = 0;
}

void EmitMeshEntryPoint(EmitterState& state) {
	state.builder.AddFunction(spv::OpFunction, TypeVoid(state), state.main_func,
	                          spv::FunctionControlMaskNone, TypeFunction(state));
	EmitLabel(state, state.builder.AllocateId());
	state.lane_half       = 0;
	const auto zero_first = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpIEqual, TypeBool(state), zero_first,
	                          EmitLocalInvocationIndex(state), ConstantU32(state, 0));
	EmitIfCondition(state, zero_first, [&] {
		for (uint32_t field = 0; field < 2; field++) {
			const auto pointer =
			    MeshElement(state, state.mesh_allocation, spv::StorageClassWorkgroup, TypeU32(state),
			                ConstantU32(state, field));
			state.builder.AddFunction(spv::OpStore, pointer, ConstantU32(state, 0));
		}
	});
	const auto& mesh = state.input_info.vertex->mesh;
	const bool  has_layer = std::ranges::any_of(state.outputs, [](const OutputBinding& output) {
		return output.kind == IR::StageOutputKind::Layer;
	});
	for (uint32_t half = 0; half < state.lane_count; half++) {
		state.lane_half    = half;
		const auto pointer = MeshElement(state, state.mesh_primitive_data, spv::StorageClassPrivate,
		                                 TypeU32(state), ConstantU32(state, half));
		state.builder.AddFunction(spv::OpStore, pointer, ConstantU32(state, 0x80000000u));
		for (const auto& output: state.outputs) {
			if (output.kind != IR::StageOutputKind::Layer) {
				continue;
			}
			const auto index    = EmitLocalInvocationIndex(state);
			const auto in_range = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpULessThan, TypeBool(state), in_range, index,
			                          ConstantU32(state, mesh.max_vertices));
			EmitIfCondition(state, in_range, [&] {
				const auto layer_ptr =
				    MeshElement(state, output.mesh_data_variable, spv::StorageClassWorkgroup,
				                TypeU32(state), index);
				state.builder.AddFunction(spv::OpStore, layer_ptr, ConstantU32(state, 0));
			});
		}
		if (state.viewport_index_variable != 0) {
			EmitMeshPerVertexStore(state, state.viewport_index_variable, ConstantU32(state, 0));
		}
	}
	state.lane_half = 0;
	state.builder.AddFunction(spv::OpFunctionCall, TypeVoid(state), state.builder.AllocateId(),
	                          state.mesh_guest_func);
	EmitBarrier(state);
	if (state.profile.mesh_as_compute) {
		EmitMeshComputeRecords(state);
		state.lane_half = 0;
		state.builder.AddFunction(spv::OpReturn);
		state.builder.AddFunction(spv::OpFunctionEnd);
		return;
	}
	const auto raw_verts = MeshLoad(state, state.mesh_allocation, spv::StorageClassWorkgroup,
	                                TypeU32(state), ConstantU32(state, 0));
	const auto raw_prims = MeshLoad(state, state.mesh_allocation, spv::StorageClassWorkgroup,
	                                TypeU32(state), ConstantU32(state, 1));
	const auto vertices  = EmitUMin32(state, raw_verts, ConstantU32(state, mesh.max_vertices));
	const auto  no_verts  = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpIEqual, TypeBool(state), no_verts, vertices,
	                          ConstantU32(state, 0));
	const auto clamped_prims =
	    EmitUMin32(state, raw_prims, ConstantU32(state, mesh.max_primitives));
	const auto primitives = state.builder.AllocateId();
	state.builder.AddFunction(spv::OpSelect, TypeU32(state), primitives, no_verts,
	                          ConstantU32(state, 0), clamped_prims);
	state.builder.AddFunction(spv::OpSetMeshOutputsEXT, vertices, primitives);
	const auto max_vertex =
	    EmitBinaryU32(state, spv::OpISub, EmitUMax32(state, vertices, ConstantU32(state, 1)),
	                  ConstantU32(state, 1));
	for (uint32_t half = 0; half < state.lane_count; half++) {
		state.lane_half      = half;
		const auto index     = EmitLocalInvocationIndex(state);
		const auto is_vertex = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpULessThan, TypeBool(state), is_vertex, index, vertices);
		EmitIfCondition(state, is_vertex, [&] {
			for (const auto& output: state.outputs) {
				if (output.kind == IR::StageOutputKind::Layer ||
				    output.kind == IR::StageOutputKind::ViewportIndex) {
					continue;
				}
				const auto type  = MeshOutputType(state, output.kind);
				const auto value =
				    MeshLoad(state, output.mesh_data_variable, spv::StorageClassPrivate, type,
				             ConstantU32(state, half));
				uint32_t pointer;
				if (output.kind == IR::StageOutputKind::ClipDistance ||
				    output.kind == IR::StageOutputKind::CullDistance) {
					pointer = state.builder.AllocateId();
					state.builder.AddFunction(
					    spv::OpAccessChain, TypePointer(state, spv::StorageClassOutput, type), pointer,
					    output.variable_id, index, ConstantU32(state, output.index));
				} else {
					pointer = MeshElement(state, output.variable_id, spv::StorageClassOutput, type, index);
				}
				state.builder.AddFunction(spv::OpStore, pointer, value);
			}
		});
		const auto is_primitive = state.builder.AllocateId();
		state.builder.AddFunction(spv::OpULessThan, TypeBool(state), is_primitive, index,
		                          primitives);
		EmitIfCondition(state, is_primitive, [&] {
			const auto packed = MeshLoad(state, state.mesh_primitive_data, spv::StorageClassPrivate,
			                             TypeU32(state), ConstantU32(state, half));
			const auto size = state.input_info.vertex->mesh.output_primitive_size;
			const auto type = MeshPrimitiveType(state);
			uint32_t   vertex[3] {};
			uint32_t   any_oob = 0;
			for (uint32_t component = 0; component < size; component++) {
				const auto raw_idx = state.builder.AllocateId();
				state.builder.AddFunction(
				    spv::OpBitFieldUExtract, TypeU32(state), raw_idx, packed,
				    ConstantU32(state, component * 10u), ConstantU32(state, 9));
				const auto oob = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpUGreaterThanEqual, TypeBool(state), oob, raw_idx,
				                          vertices);
				if (any_oob == 0) {
					any_oob = oob;
				} else {
					const auto merged = state.builder.AllocateId();
					state.builder.AddFunction(spv::OpLogicalOr, TypeBool(state), merged, any_oob,
					                          oob);
					any_oob = merged;
				}
				vertex[component] = EmitUMin32(state, raw_idx, max_vertex);
			}
			auto primitive = vertex[0];
			if (size > 1u) {
				primitive = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpCompositeConstruct, type, primitive,
				                          std::span<const uint32_t>(vertex, size));
			}
			state.builder.AddFunction(
			    spv::OpStore,
			    MeshElement(state, state.mesh_primitives, spv::StorageClassOutput, type, index),
			    primitive);
			const auto null_bit =
			    EmitBinaryU32(state, spv::OpBitwiseAnd, packed, ConstantU32(state, 0x80000000u));
			const auto culled = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpINotEqual, TypeBool(state), culled, null_bit,
			                          ConstantU32(state, 0));
			const auto oob_culled = state.builder.AllocateId();
			state.builder.AddFunction(spv::OpLogicalOr, TypeBool(state), oob_culled, culled,
			                          any_oob);
			auto decision = oob_culled;
			for (const auto& output: state.outputs) {
				if (output.kind != IR::StageOutputKind::Layer) {
					continue;
				}
				const auto layer = MeshLoad(state, output.mesh_data_variable,
				                            spv::StorageClassWorkgroup, TypeU32(state),
				                            vertex[state.input_info.vertex->mesh.provoking_vertex]);
				const auto base =
				    state.builder.SpecConstant(TypeU32(state), MeshLayerBaseSpecId, 0u);
				const auto count =
				    state.builder.SpecConstant(TypeU32(state), MeshLayerCountSpecId, 0u);
				const auto relative   = EmitBinaryU32(state, spv::OpISub, layer, base);
				const auto unwindowed = state.builder.AllocateId();
				const auto in_range   = state.builder.AllocateId();
				const auto inside     = state.builder.AllocateId();
				const auto outside    = state.builder.AllocateId();
				const auto selected   = state.builder.AllocateId();
				const auto discarded  = state.builder.AllocateId();
				state.builder.AddFunction(spv::OpIEqual, TypeBool(state), unwindowed, count,
				                          ConstantU32(state, 0));
				state.builder.AddFunction(spv::OpULessThan, TypeBool(state), in_range, relative,
				                          count);
				state.builder.AddFunction(spv::OpLogicalOr, TypeBool(state), inside, unwindowed,
				                          in_range);
				state.builder.AddFunction(spv::OpLogicalNot, TypeBool(state), outside, inside);
				state.builder.AddFunction(spv::OpSelect, TypeU32(state), selected, inside, relative,
				                          ConstantU32(state, 0));
				state.builder.AddFunction(spv::OpLogicalOr, TypeBool(state), discarded, decision,
				                          outside);
				decision = discarded;
				state.builder.AddFunction(
				    spv::OpStore, MeshPrimitiveMember(state, TypeU32(state), index, 1), selected);
			}
			if (state.viewport_index_variable != 0) {
				// Same encoding as the compute fallback: take the provoking vertex's
				// guest viewport and clamp it to the active viewport window. The host
				// enables all viewport_slots when ViewportIndex is exported.
				const auto raw = MeshLoad(state, state.viewport_index_variable,
				                          spv::StorageClassWorkgroup, TypeU32(state),
				                          vertex[mesh.provoking_vertex]);
				const auto count =
				    state.builder.SpecConstant(TypeU32(state), MeshViewportCountSpecId,
				                               MeshViewportCountDefault);
				const auto limit =
				    EmitBinaryU32(state, spv::OpISub, count, ConstantU32(state, 1u));
				const auto viewport = EmitUMin32(state, raw, limit);
				state.builder.AddFunction(
				    spv::OpStore,
				    MeshPrimitiveMember(state, TypeU32(state), index, MeshViewportMember(has_layer)),
				    viewport);
			}
			state.builder.AddFunction(
			    spv::OpStore, MeshPrimitiveMember(state, TypeBool(state), index, 0), decision);
		});
	}
	state.lane_half = 0;
	state.builder.AddFunction(spv::OpReturn);
	state.builder.AddFunction(spv::OpFunctionEnd);
}

}

namespace Libs::Graphics::ShaderRecompiler::Spirv {

uint32_t MeshWorkgroupBytes(std::span<const uint32_t> spirv) {
	if (spirv.size() < 5u || spirv[0] != spv::MagicNumber) {
		return 0;
	}
	std::unordered_set<uint32_t>           aliased;
	std::unordered_map<uint32_t, uint64_t> array_strides;
	std::unordered_map<uint64_t, uint64_t> member_offsets;
	std::unordered_map<uint32_t, uint64_t> constants;
	std::unordered_map<uint32_t, uint64_t> type_sizes;
	std::unordered_map<uint32_t, uint32_t> workgroup_pointer_elem;
	uint64_t                               total       = 0;
	uint64_t                               aliased_max = 0;
	for (size_t at = 5; at < spirv.size();) {
		const uint32_t count = spirv[at] >> spv::WordCountShift;
		if (count == 0 || at + count > spirv.size()) {
			return 0;
		}
		const auto opcode = static_cast<spv::Op>(spirv[at] & spv::OpCodeMask);
		if (opcode == spv::OpFunction) break;
		if (opcode == spv::OpDecorate && count >= 3u) {
			const auto deco = static_cast<spv::Decoration>(spirv[at + 2u]);
			if (deco == spv::DecorationAliased) {
				aliased.insert(spirv[at + 1u]);
			} else if (deco == spv::DecorationArrayStride && count >= 4u) {
				array_strides[spirv[at + 1u]] = spirv[at + 3u];
			}
		} else if (opcode == spv::OpMemberDecorate && count >= 5u &&
		           static_cast<spv::Decoration>(spirv[at + 3u]) == spv::DecorationOffset) {
			const uint64_t key = (static_cast<uint64_t>(spirv[at + 1u]) << 32u) | spirv[at + 2u];
			member_offsets[key] = spirv[at + 4u];
		} else if ((opcode == spv::OpConstant || opcode == spv::OpSpecConstant) && count == 4u) {
			constants[spirv[at + 2u]] = spirv[at + 3u];
		} else if (opcode == spv::OpTypeBool && count >= 2u) {
			type_sizes[spirv[at + 1u]] = 4u;
		} else if ((opcode == spv::OpTypeInt || opcode == spv::OpTypeFloat) && count >= 3u) {
			type_sizes[spirv[at + 1u]] = std::max<uint64_t>(spirv[at + 2u] / 8u, 1u);
		} else if (opcode == spv::OpTypeArray && count >= 4u) {
			const auto elem = type_sizes.find(spirv[at + 2u]);
			const auto len  = constants.find(spirv[at + 3u]);
			if (elem != type_sizes.end() && len != constants.end()) {
				const auto     stride_it = array_strides.find(spirv[at + 1u]);
				const uint64_t stride    = stride_it != array_strides.end() ? stride_it->second : elem->second;
				type_sizes[spirv[at + 1u]] = std::min<uint64_t>(stride * len->second, UINT32_MAX);
			}
		} else if (opcode == spv::OpTypeStruct && count >= 2u) {
			uint64_t end = 0;
			for (uint32_t i = 2u; i < count; i++) {
				const uint64_t key = (static_cast<uint64_t>(spirv[at + 1u]) << 32u) | (i - 2u);
				const auto member = type_sizes.find(spirv[at + i]);
				const auto offset = member_offsets.find(key);
				if (member == type_sizes.end() || offset == member_offsets.end()) {
					end = UINT32_MAX;
					break;
				}
				end = std::max(end, offset->second + member->second);
			}
			type_sizes[spirv[at + 1u]] = std::min<uint64_t>(end, UINT32_MAX);
		} else if (opcode == spv::OpTypePointer && count >= 4u &&
		           static_cast<spv::StorageClass>(spirv[at + 2u]) == spv::StorageClassWorkgroup) {
			workgroup_pointer_elem[spirv[at + 1u]] = spirv[at + 3u];
		} else if (opcode == spv::OpVariable && count >= 4u &&
		           static_cast<spv::StorageClass>(spirv[at + 3u]) == spv::StorageClassWorkgroup) {
			const auto ptr = workgroup_pointer_elem.find(spirv[at + 1u]);
			if (ptr == workgroup_pointer_elem.end()) return 0;
			const auto size = type_sizes.find(ptr->second);
			if (size == type_sizes.end()) return 0;
			if (aliased.contains(spirv[at + 2u])) {
				aliased_max = std::max(aliased_max, size->second);
			} else {
				total += size->second;
			}
		}
		at += count;
	}
	return static_cast<uint32_t>(
	    std::min<uint64_t>(total + aliased_max, std::numeric_limits<uint32_t>::max()));
}

std::vector<uint32_t> EmitMeshReadbackVertex(std::span<const IR::StageOutput> outputs, bool) {
	using namespace Libs::Graphics::MeshFallback;
	struct Entry {
		const IR::StageOutput* output;
		uint32_t               word;
		bool                   position;
	};
	std::vector<Entry> entries;
	uint32_t           word           = 0;
	uint32_t           clip_distances = 0;
	uint32_t           cull_distances = 0;
	bool               has_layer      = false;
	bool               has_viewport   = false;
	bool               has_position   = false;
	for (const auto& output: outputs) {
		if (output.kind == IR::StageOutputKind::ClipDistance) {
			clip_distances = std::max(clip_distances, output.index + 1u);
		} else if (output.kind == IR::StageOutputKind::CullDistance) {
			cull_distances = std::max(cull_distances, output.index + 1u);
		} else if (output.kind == IR::StageOutputKind::Layer) {
			has_layer = true;
		} else if (output.kind == IR::StageOutputKind::ViewportIndex) {
			has_viewport = true;
		} else if (output.kind == IR::StageOutputKind::Position) {
			entries.push_back({&output, word, true});
			has_position = true;
			word += 4u;
		} else if (output.kind == IR::StageOutputKind::Parameter) {
			entries.push_back({&output, word, false});
			word += 4u;
		}
	}
	if (!has_position) return {};

	Builder b(0x00010300u);
	b.RequireCapability(spv::CapabilityShader);
	if (has_layer || has_viewport) {
		b.RequireVersion(0x00010500u);
	}
	if (has_layer) {
		b.RequireCapability(spv::CapabilityShaderLayer);
	}
	if (has_viewport) {
		b.RequireCapability(spv::CapabilityShaderViewportIndex);
	}
	if (clip_distances != 0) {
		b.RequireCapability(spv::CapabilityClipDistance);
	}
	if (cull_distances != 0) {
		b.RequireCapability(spv::CapabilityCullDistance);
	}
	b.RequireCapability(spv::CapabilityInt64);
	b.RequireCapability(spv::CapabilityPhysicalStorageBufferAddresses);
	b.RequireExtension("SPV_KHR_physical_storage_buffer");
	b.AddMemoryModel(spv::AddressingModelPhysicalStorageBuffer64, spv::MemoryModelGLSL450);

	const auto u32   = b.Type(spv::OpTypeInt, 32u, 0u);
	const auto i32   = b.Type(spv::OpTypeInt, 32u, 1u);
	const auto u64   = b.Type(spv::OpTypeInt, 64u, 0u);
	const auto f32   = b.Type(spv::OpTypeFloat, 32u);
	const auto vec4  = b.Type(spv::OpTypeVector, f32, 4u);
	const auto boolt = b.Type(spv::OpTypeBool);
	const auto voidt = b.Type(spv::OpTypeVoid);
	const auto fn    = b.Type(spv::OpTypeFunction, voidt);

	const auto C = [&](uint32_t value) { return b.Constant(spv::OpConstant, u32, value); };
	const auto C64 = [&](uint64_t value) {
		return b.Constant(spv::OpConstant, u64, static_cast<uint32_t>(value),
		                  static_cast<uint32_t>(value >> 32u));
	};
	const auto F = [&](float value) {
		return b.Constant(spv::OpConstant, f32, std::bit_cast<uint32_t>(value));
	};

	const auto ptr_push_u32 = b.Type(spv::OpTypePointer, spv::StorageClassPushConstant, u32);
	const auto ptr_in_i32   = b.Type(spv::OpTypePointer, spv::StorageClassInput, i32);
	const auto ptr_u32      = b.Type(spv::OpTypePointer, spv::StorageClassPhysicalStorageBuffer, u32);
	const auto ptr_f32      = b.Type(spv::OpTypePointer, spv::StorageClassPhysicalStorageBuffer, f32);
	const auto ptr_out_vec4 = b.Type(spv::OpTypePointer, spv::StorageClassOutput, vec4);
	const auto ptr_out_f32  = b.Type(spv::OpTypePointer, spv::StorageClassOutput, f32);
	const auto ptr_out_u32  = b.Type(spv::OpTypePointer, spv::StorageClassOutput, u32);

	// Second push range starts at RecordPushOffset; declare only the address dwords.
	const auto push_array = b.DecoratedType(
	    spv::OpTypeArray, {{spv::OpDecorate, {spv::DecorationArrayStride, 4u}}}, u32,
	    C(RecordPushOffset / sizeof(uint32_t) + RecordPushDwords));
	const auto push_type = b.DecoratedType(
	    spv::OpTypeStruct,
	    {{spv::OpMemberDecorate, {0u, spv::DecorationOffset, 0u}},
	     {spv::OpDecorate, {spv::DecorationBlock}}},
	    push_array);
	const auto push = b.DefineGlobalVariable(
	    b.Type(spv::OpTypePointer, spv::StorageClassPushConstant, push_type),
	    spv::StorageClassPushConstant);
	b.AddName(push_type, "PushDataAndMeshRecordAddress");

	std::vector<uint32_t> interfaces;
	const auto vertex_index = b.DefineGlobalVariable(ptr_in_i32, spv::StorageClassInput);
	b.AddName(vertex_index, "gl_VertexIndex");
	b.AddAnnotation(spv::OpDecorate, vertex_index, spv::DecorationBuiltIn, spv::BuiltInVertexIndex);
	interfaces.push_back(vertex_index);
	const auto instance_index = b.DefineGlobalVariable(ptr_in_i32, spv::StorageClassInput);
	b.AddName(instance_index, "gl_InstanceIndex");
	b.AddAnnotation(spv::OpDecorate, instance_index, spv::DecorationBuiltIn, spv::BuiltInInstanceIndex);
	interfaces.push_back(instance_index);

	const auto per_vertex = b.DecoratedType(
	    spv::OpTypeStruct,
	    {{spv::OpMemberDecorate, {0u, spv::DecorationBuiltIn, spv::BuiltInPosition}},
	     {spv::OpDecorate, {spv::DecorationBlock}}},
	    vec4);
	const auto per_vertex_out = b.DefineGlobalVariable(
	    b.Type(spv::OpTypePointer, spv::StorageClassOutput, per_vertex), spv::StorageClassOutput);
	b.AddName(per_vertex_out, "gl_PerVertex");
	interfaces.push_back(per_vertex_out);

	uint32_t layer_out         = 0;
	uint32_t viewport_out      = 0;
	uint32_t clip_distance_out = 0;
	uint32_t cull_distance_out = 0;
	if (has_layer) {
		layer_out = b.DefineGlobalVariable(ptr_out_u32, spv::StorageClassOutput);
		b.AddName(layer_out, "gl_Layer");
		b.AddAnnotation(spv::OpDecorate, layer_out, spv::DecorationBuiltIn, spv::BuiltInLayer);
		interfaces.push_back(layer_out);
	}
	if (has_viewport) {
		viewport_out = b.DefineGlobalVariable(ptr_out_u32, spv::StorageClassOutput);
		b.AddName(viewport_out, "gl_ViewportIndex");
		b.AddAnnotation(spv::OpDecorate, viewport_out, spv::DecorationBuiltIn,
		                spv::BuiltInViewportIndex);
		interfaces.push_back(viewport_out);
	}
	const auto DistanceArray = [&](uint32_t count, spv::BuiltIn builtin, const char* name) {
		const auto array = b.DecoratedType(
		    spv::OpTypeArray, {{spv::OpDecorate, {spv::DecorationArrayStride, 4u}}}, f32, C(count));
		const auto variable = b.DefineGlobalVariable(
		    b.Type(spv::OpTypePointer, spv::StorageClassOutput, array), spv::StorageClassOutput);
		b.AddName(variable, name);
		b.AddAnnotation(spv::OpDecorate, variable, spv::DecorationBuiltIn, builtin);
		interfaces.push_back(variable);
		return variable;
	};
	if (clip_distances != 0) {
		clip_distance_out = DistanceArray(clip_distances, spv::BuiltInClipDistance, "gl_ClipDistance");
	}
	if (cull_distances != 0) {
		cull_distance_out = DistanceArray(cull_distances, spv::BuiltInCullDistance, "gl_CullDistance");
	}

	std::vector<uint32_t> parameter_vars;
	for (const auto& entry: entries) {
		if (entry.position) continue;
		const auto var = b.DefineGlobalVariable(ptr_out_vec4, spv::StorageClassOutput);
		b.AddName(var, entry.output->debug_name.c_str());
		b.AddAnnotation(spv::OpDecorate, var, spv::DecorationLocation, entry.output->location);
		interfaces.push_back(var);
		parameter_vars.push_back(var);
	}

	const auto main = b.AllocateId();
	b.AddFunction(spv::OpFunction, voidt, main, spv::FunctionControlMaskNone, fn);
	const auto label = b.AllocateId();
	b.AddFunction(spv::OpLabel, label);
	const auto position_ptr = b.AllocateId();
	b.AddFunction(spv::OpAccessChain, ptr_out_vec4, position_ptr, per_vertex_out, C(0));
	b.AddEntryPoint(spv::ExecutionModelVertex, main, "main", interfaces);
	b.RequireCapability(spv::CapabilitySignedZeroInfNanPreserve);
	b.RequireExtension("SPV_KHR_float_controls");
	b.AddExecutionMode(main, spv::ExecutionModeSignedZeroInfNanPreserve, 32u);

	const auto load_push = [&](uint32_t member) {
		const auto ptr = b.AllocateId();
		b.AddFunction(spv::OpAccessChain, ptr_push_u32, ptr, push, C(0),
		              C(RecordPushOffset / sizeof(uint32_t) + member));
		const auto value = b.AllocateId();
		b.AddFunction(spv::OpLoad, u32, value, ptr);
		return value;
	};
	const auto load_word = [&](uint32_t base, uint32_t index) {
		const auto w = b.AllocateId();
		b.AddFunction(spv::OpUConvert, u64, w, index);
		const auto bytes = b.AllocateId();
		b.AddFunction(spv::OpShiftLeftLogical, u64, bytes, w, C64(2));
		const auto addr = b.AllocateId();
		b.AddFunction(spv::OpIAdd, u64, addr, base, bytes);
		const auto ptr = b.AllocateId();
		b.AddFunction(spv::OpConvertUToPtr, ptr_u32, ptr, addr);
		const auto value = b.AllocateId();
		b.AddFunction(spv::OpLoad, u32, value, ptr, spv::MemoryAccessAlignedMask, 4u);
		return value;
	};
	const auto load_float = [&](uint32_t base, uint32_t index) {
		const auto w = b.AllocateId();
		b.AddFunction(spv::OpUConvert, u64, w, index);
		const auto bytes = b.AllocateId();
		b.AddFunction(spv::OpShiftLeftLogical, u64, bytes, w, C64(2));
		const auto addr = b.AllocateId();
		b.AddFunction(spv::OpIAdd, u64, addr, base, bytes);
		const auto ptr = b.AllocateId();
		b.AddFunction(spv::OpConvertUToPtr, ptr_f32, ptr, addr);
		const auto value = b.AllocateId();
		b.AddFunction(spv::OpLoad, f32, value, ptr, spv::MemoryAccessAlignedMask, 4u);
		return value;
	};
	const auto load_vec4 = [&](uint32_t base, uint32_t index) {
		std::array<uint32_t, 4> parts {};
		for (uint32_t i = 0; i < 4u; i++) {
			const auto at = b.AllocateId();
			b.AddFunction(spv::OpIAdd, u32, at, index, C(i));
			parts[i] = load_float(base, at);
		}
		const auto value = b.AllocateId();
		b.AddFunction(spv::OpCompositeConstruct, vec4, value, parts[0], parts[1], parts[2], parts[3]);
		return value;
	};

	const auto u64_of = [&](uint32_t value) {
		const auto out = b.AllocateId();
		b.AddFunction(spv::OpUConvert, u64, out, value);
		return out;
	};
	const auto add = [&](uint32_t type, uint32_t lhs, uint32_t rhs) {
		const auto out = b.AllocateId();
		b.AddFunction(spv::OpIAdd, type, out, lhs, rhs);
		return out;
	};
	const auto mul = [&](uint32_t type, uint32_t lhs, uint32_t rhs) {
		const auto out = b.AllocateId();
		b.AddFunction(spv::OpIMul, type, out, lhs, rhs);
		return out;
	};
	const auto u32_of_i32 = [&](uint32_t value) {
		const auto out = b.AllocateId();
		b.AddFunction(spv::OpBitcast, u32, out, value);
		return out;
	};
	const auto umin = [&](uint32_t lhs, uint32_t rhs) {
		const auto less = b.AllocateId();
		b.AddFunction(spv::OpULessThan, boolt, less, lhs, rhs);
		const auto out = b.AllocateId();
		b.AddFunction(spv::OpSelect, u32, out, less, lhs, rhs);
		return out;
	};

	const auto lo = load_push(0);
	const auto hi = load_push(1);
	const auto lo64 = u64_of(lo);
	const auto hi64 = u64_of(hi);
	const auto hi_shift = b.AllocateId();
	b.AddFunction(spv::OpShiftLeftLogical, u64, hi_shift, hi64, C64(32));
	const auto address = b.AllocateId();
	b.AddFunction(spv::OpBitwiseOr, u64, address, lo64, hi_shift);

	const auto iid = b.AllocateId();
	b.AddFunction(spv::OpLoad, i32, iid, instance_index);
	const auto vid = b.AllocateId();
	b.AddFunction(spv::OpLoad, i32, vid, vertex_index);
	const auto group = u32_of_i32(iid);
	const auto vertex = u32_of_i32(vid);
	const auto block_words = load_word(address, C(WBlockWords));
	const auto group64 = u64_of(group);
	const auto block_offset = mul(u64, group64, u64_of(block_words));
	const auto block_bytes = b.AllocateId();
	b.AddFunction(spv::OpShiftLeftLogical, u64, block_bytes, block_offset, C64(2));
	const auto block = b.AllocateId();
	b.AddFunction(spv::OpIAdd, u64, block, address, block_bytes);

	const auto vertex_count = load_word(block, C(WVertexCount));
	const auto primitive_count = load_word(block, C(WPrimitiveCount));
	const auto max_primitives = load_word(block, C(WMaxPrimitives));
	const auto corners = load_word(block, C(WCornerCount));
	const auto vertex_stride = load_word(block, C(WVertexStride));
	const auto vertex_base = load_word(block, C(WVertexBase));
	const auto primitive_base = load_word(block, C(WPrimitiveBase));
	const auto max_vertices = load_word(block, C(WMaxVertices));

	const auto prim = b.AllocateId();
	b.AddFunction(spv::OpUDiv, u32, prim, vertex, corners);
	const auto corner = b.AllocateId();
	b.AddFunction(spv::OpUMod, u32, corner, vertex, corners);
	const auto max_prim = add(u32, max_primitives, C(0xFFFFFFFFu));
	const auto safe_prim = umin(prim, max_prim);
	const auto prim_index = add(u32, primitive_base, mul(u32, safe_prim, C(PrimitiveStride)));
	const auto corner_index = add(u32, prim_index, corner);
	const auto index = load_word(block, corner_index);
	const auto max_vertex = add(u32, max_vertices, C(0xFFFFFFFFu));
	const auto safe_vertex = umin(index, max_vertex);
	const auto vertex_index_word = add(u32, vertex_base, mul(u32, safe_vertex, vertex_stride));

	const auto inside_primitive = b.AllocateId();
	b.AddFunction(spv::OpULessThan, boolt, inside_primitive, prim, primitive_count);
	const auto inside_vertex = b.AllocateId();
	b.AddFunction(spv::OpULessThan, boolt, inside_vertex, index, vertex_count);
	const auto flags = load_word(block, add(u32, prim_index, C(PrimitiveFlags)));
	const auto culled_bits = b.AllocateId();
	b.AddFunction(spv::OpBitwiseAnd, u32, culled_bits, flags, C(PrimitiveCulled));
	const auto culled = b.AllocateId();
	b.AddFunction(spv::OpINotEqual, boolt, culled, culled_bits, C(0));
	const auto not_culled = b.AllocateId();
	b.AddFunction(spv::OpLogicalNot, boolt, not_culled, culled);
	const auto inside_prim_and_vertex = b.AllocateId();
	b.AddFunction(spv::OpLogicalAnd, boolt, inside_prim_and_vertex, inside_primitive, inside_vertex);
	const auto valid = b.AllocateId();
	b.AddFunction(spv::OpLogicalAnd, boolt, valid, inside_prim_and_vertex, not_culled);

	const auto bool4 = b.Type(spv::OpTypeVector, boolt, 4u);
	const auto valid4 = b.AllocateId();
	b.AddFunction(spv::OpCompositeConstruct, bool4, valid4, valid, valid, valid, valid);
	// NaN positions are not a portable discard (Vulkan leaves NaN clipping undefined).
	// (2,2,2,1) is outside x/y clip in both [-w,w] and [0,w] modes; depth clamping
	// only affects z, so an invalid vertex never rasterizes.
	const auto discard4 =
	    b.Constant(spv::OpConstantComposite, vec4, F(2.0f), F(2.0f), F(2.0f), F(1.0f));
	const auto position = load_vec4(block, vertex_index_word);
	const auto position_out = b.AllocateId();
	b.AddFunction(spv::OpSelect, vec4, position_out, valid4, position, discard4);
	b.AddFunction(spv::OpStore, position_ptr, position_out);

	if (layer_out != 0) {
		const auto layer = load_word(block, add(u32, prim_index, C(PrimitiveLayer)));
		b.AddFunction(spv::OpStore, layer_out, layer);
	}
	if (viewport_out != 0) {
		const auto viewport = load_word(block, add(u32, prim_index, C(PrimitiveViewport)));
		b.AddFunction(spv::OpStore, viewport_out, viewport);
	}
	const auto zero_f32 = F(0.0f);
	for (uint32_t i = 0; i < clip_distances; i++) {
		const auto distance = load_float(
		    block, add(u32, vertex_index_word, C(VertexDistanceBase(word / 4u) + i)));
		const auto selected = b.AllocateId();
		b.AddFunction(spv::OpSelect, f32, selected, valid, distance, zero_f32);
		const auto ptr = b.AllocateId();
		b.AddFunction(spv::OpAccessChain, ptr_out_f32, ptr, clip_distance_out, C(i));
		b.AddFunction(spv::OpStore, ptr, selected);
	}
	for (uint32_t i = 0; i < cull_distances; i++) {
		const auto distance = load_float(
		    block, add(u32, vertex_index_word,
		               C(VertexDistanceBase(word / 4u) + clip_distances + i)));
		const auto selected = b.AllocateId();
		b.AddFunction(spv::OpSelect, f32, selected, valid, distance, zero_f32);
		const auto ptr = b.AllocateId();
		b.AddFunction(spv::OpAccessChain, ptr_out_f32, ptr, cull_distance_out, C(i));
		b.AddFunction(spv::OpStore, ptr, selected);
	}

	uint32_t parameter = 0;
	for (const auto& entry: entries) {
		if (entry.position) continue;
		const auto param = load_vec4(block, add(u32, vertex_index_word, C(entry.word)));
		const auto zero = b.Constant(spv::OpConstantComposite, vec4, F(0.0f), F(0.0f), F(0.0f), F(0.0f));
		const auto selected = b.AllocateId();
		b.AddFunction(spv::OpSelect, vec4, selected, valid4, param, zero);
		b.AddFunction(spv::OpStore, parameter_vars[parameter], selected);
		parameter++;
	}

	b.AddFunction(spv::OpReturn);
	b.AddFunction(spv::OpFunctionEnd);
	return b.Build();
}

}
