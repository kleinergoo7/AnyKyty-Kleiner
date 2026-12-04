#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"

#include "common/assert.h"
#include "common/logging/log.h"
#include "graphics/shader/recompiler/backend/spirv/SpirvForwarding.h"
#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInternal.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics::ShaderRecompiler::Spirv {

namespace {

[[noreturn]] void Fail(const IR::Program& program, const char* reason) {
	EXIT("SPIR-V validation failed: hash=0x%016" PRIx64 " stage=%u reason=%s\n",
	     program.shader_hash, static_cast<unsigned>(program.stage), reason);
}

bool UsesSubgroupOperations(const Builder& builder) {
	constexpr std::array Capabilities {spv::CapabilityGroupNonUniform,         spv::CapabilityGroupNonUniformVote,
	                                   spv::CapabilityGroupNonUniformArithmetic, spv::CapabilityGroupNonUniformBallot,
	                                   spv::CapabilityGroupNonUniformShuffle,    spv::CapabilityGroupNonUniformShuffleRelative,
	                                   spv::CapabilityGroupNonUniformClustered,  spv::CapabilityGroupNonUniformQuad};
	return std::ranges::any_of(Capabilities, [&](spv::Capability capability) { return builder.HasCapability(capability); });
}

bool Wave32ScopeIsAll() {
	const auto* value     = std::getenv("KYTY_WAVE32_STAGE_SCOPE");
	const bool  stage_all = value != nullptr && std::strcmp(value, "all") == 0;
	[[maybe_unused]] static const bool announced = [stage_all]() {
		Log::WriteToConsoleAndLog(stage_all
		                              ? "KYTY_WAVE32_STAGE_SCOPE=all: Wave32 isolation is stage-independent (A/B baseline)\n"
		                              : "KYTY_WAVE32_STAGE_SCOPE=compute: Wave32 isolation for Compute/Mesh-as-compute only (default)\n");
		return true;
	}();
	return stage_all;
}

}

bool UsesMipStats(const IR::Program& program) {
	if (program.stage != ShaderType::Pixel) {
		return false;
	}
	const auto& images = program.info.images;
	const auto drawn = [&](uint32_t resource) {
		return resource < images.size() && !images[resource].heap &&
		       images[resource].table_capacity == 0u;
	};
	for (const auto* block: program.blocks) {
		for (const auto& inst: *block) {
			if (inst.GetOpcode() != IR::ValueOpcode::ImageSampleRaw) {
				continue;
			}
			const auto index = inst.Flags<IR::MemoryFlags>().index;
			if (index >= program.memory_info.size()) {
				continue;
			}
			const auto resource = program.memory_info[index].resource;
			if (drawn(resource)) {
				return true;
			}
			if (resource < images.size() &&
			    std::ranges::any_of(images[resource].indirect_resources, drawn)) {
				return true;
			}
		}
	}
	return false;
}

std::vector<uint32_t> EmitProgram(IR::Program& program, ShaderStageInputInfo input_info,
                                  uint32_t push_data_start_dword, const Profile& profile,
                                  bool emit_debug_info,
                                  bool mip_stats_records, SplitHints* split_hints, uint8_t* bvh_paths) {
	using namespace Emitter;

	if (!program.srt_plan_complete || !program.resource_tracking_complete ||
	    !program.shader_info_complete) {
		Fail(program, "SPIR-V emitter requires a fully planned native shader program");
	}
	IR::ValidateProgram(program);
	program.bindings = {.push_data_start_dword = push_data_start_dword};
	if (program.stage == ShaderType::Mesh && profile.mesh_as_compute && input_info.vertex != nullptr &&
	    input_info.vertex->user_clip_planes != 0) {
		// Materialize the synthetic user-clip outputs in the IR before emitting. The
		// host record layout and readback VS read this vector, so they see exactly the
		// same outputs as the writer (previously only the emitter's local list had them).
		uint32_t clip_count = 0;
		bool     marked     = false;
		for (const auto& output: program.info.outputs) {
			if (output.kind == IR::StageOutputKind::ClipDistance) {
				clip_count = std::max(clip_count, output.index + 1u);
			}
			marked = marked || output.debug_name == "kyty:user-clip";
		}
		if (!marked) {
			for (auto mask = input_info.vertex->user_clip_planes; mask != 0; mask &= mask - 1u) {
				program.info.outputs.push_back(
				    {IR::StageOutputKind::ClipDistance, clip_count++, 0xffffu, "kyty:user-clip"});
			}
		}
	}
	const auto* workgroup = ShaderWorkgroupInput(program.stage, input_info);
	const auto host_subgroup_size =
	    workgroup != nullptr ? workgroup->host_subgroup_size : profile.host_subgroup_size;
	Profile effective_profile = profile;
	const bool wave32_isolated =
	    program.wave_size == 32u && host_subgroup_size > 32u && !program.lane_local;
	const bool wave32_stage_allowed = Wave32ScopeIsAll() || program.stage == ShaderType::Compute ||
	                                  (program.stage == ShaderType::Mesh && profile.mesh_as_compute);
	effective_profile.guest_wave32  = wave32_isolated && wave32_stage_allowed;
	EmitterState state(program, input_info, effective_profile);
	state.bvh_paths = bvh_paths;
	if (bvh_paths != nullptr) *bvh_paths = static_cast<uint8_t>(BvhPath::Recorded);
	if (emit_debug_info) {
		char name[64];
		std::snprintf(name, sizeof(name), "rdna2-%016" PRIx64 "-block-byte-pc-plus-one",
		              program.shader_hash);
		state.debug_source = state.builder.AddString(name);
		state.builder.EnableNames();
	}
	state.mip_stats_records     = mip_stats_records;
	state.split_hints           = split_hints;
	state.lane_count =
	    workgroup != nullptr && program.wave_size == 64u && workgroup->host_subgroup_size == 32u &&
	            !program.lane_local
	        ? 2u
	        : 1u;
	state.lds_last_lane_stores =
	    program.stage == ShaderType::Compute && workgroup != nullptr && split_hints == nullptr &&
	    program.wave_size == 64u && workgroup->host_subgroup_size == 64u && !program.lane_local &&
	    program.info.uses_lds && state.lds_storage_class == spv::StorageClassWorkgroup;
	DefineModule(state);
	EmitProgram(state);
	if (profile.maximal_reconvergence && (split_hints != nullptr || UsesSubgroupOperations(state.builder))) {
		state.builder.RequireExtension("SPV_KHR_maximal_reconvergence");
		state.builder.AddExecutionMode(state.main_func, spv::ExecutionModeMaximallyReconvergesKHR);
	}
	const auto execution_model =
	    state.profile.mesh_as_compute && state.program.stage == ShaderType::Mesh
	        ? spv::ExecutionModelGLCompute
	        : ExecutionModelForStage(state.program.stage);
	state.builder.AddEntryPoint(execution_model, state.main_func,
	                            "main", state.interface_variables);

	auto module = state.builder.Build();
	ForwardMaskedSelects(module, ForwardingMinBodyWords, state.fault_buffer_variable);
	if (split_hints == nullptr && !Canonicalize(module)) {
		Fail(program, "cannot canonicalize emitted module");
	}
	return module;
}

}
