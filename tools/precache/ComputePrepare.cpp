#include "ComputePrepare.h"

#include "common/fallback.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/recompiler/ir/passes/ResourceTracking.h"
#include "graphics/shader/shaderCompiler.h"

#include <fmt/format.h>

#include <algorithm>
#include <iterator>
#include <unordered_set>

namespace Libs::Graphics {

ShaderComputeInputInfo ComputeHeaderInput(const ComputeHeader& header) {
	ShaderComputeInputInfo info {};
	std::ranges::copy(header.threads, info.threads_num);
	info.wave_size           = Pm4::ComputeWaveSize(header.modifier);
	info.float_mode          = KYTY_PM4_GET(header.rsrc1, COMPUTE_PGM_RSRC1, FLOAT_MODE);
	info.workgroup_register  = KYTY_PM4_GET(header.rsrc2, COMPUTE_PGM_RSRC2, USER_SGPR);
	info.lds_size_dwords     = 128u * KYTY_PM4_GET(header.rsrc2, COMPUTE_PGM_RSRC2, LDS_SIZE);
	info.scratch_size_dwords = header.scratch;
	info.thread_ids_num      = 1 + KYTY_PM4_GET(header.rsrc2, COMPUTE_PGM_RSRC2, TIDIG_COMP_CNT);
	info.group_id[0]         = KYTY_PM4_GET(header.rsrc2, COMPUTE_PGM_RSRC2, TGID_X_EN);
	info.group_id[1]         = KYTY_PM4_GET(header.rsrc2, COMPUTE_PGM_RSRC2, TGID_Y_EN);
	info.group_id[2]         = KYTY_PM4_GET(header.rsrc2, COMPUTE_PGM_RSRC2, TGID_Z_EN);
	info.tg_size_en          = KYTY_PM4_GET(header.rsrc2, COMPUTE_PGM_RSRC2, TG_SIZE_EN);
	info.host_subgroup_size  = 32;
	return info;
}

bool SameComputeHeader(const ShaderComputeInputInfo& recorded, const ShaderComputeInputInfo& header) {
	auto shape               = recorded;
	shape.host_subgroup_size = header.host_subgroup_size;
	shape.async_compute      = header.async_compute;
	std::vector<uint32_t> left;
	std::vector<uint32_t> right;
	BuildStageStaticKey(shape, left);
	BuildStageStaticKey(header, right);
	return left == right;
}

namespace {

constexpr size_t MaxCallerFunctionCodes = 256;

void PrepareLinkedModules(uint64_t hash, const ShaderRecompiler::Decoder::Program& decoded,
                          const std::vector<uint32_t>& function_code, ShaderComputeInputInfo info,
                          ShaderRecompiler::CompileOptions options, const std::vector<uint32_t>& user_data,
                          std::span<const ManifestModule> recorded, std::unordered_set<uint64_t>& identities,
                          PreparedComputeRecipe& prepared) {
	options.input_info.compute = &info;
	for (const auto& inst: decoded.instructions) {
		if (inst.unsupported_reason.empty()) continue;
		prepared.refusal = fmt::format("unsupported instruction at 0x{:x}: {}", inst.pc, inst.unsupported_reason);
		return;
	}
	struct Group {
		bool                        runtime_buffers  = false;
		bool                        runtime_samplers = false;
		bool                        from_records     = false;
		std::vector<ManifestModule> records;
	};
	std::vector<Group> groups;
	const auto add_group = [&](bool runtime_buffers, bool runtime_samplers) {
		const auto found = std::ranges::find_if(groups, [&](const Group& group) {
			return group.runtime_buffers == runtime_buffers && group.runtime_samplers == runtime_samplers;
		});
		if (found != groups.end()) return found;
		groups.push_back({.runtime_buffers = runtime_buffers, .runtime_samplers = runtime_samplers});
		return std::prev(groups.end());
	};
	for (const auto& record: recorded) {
		const auto* input = std::get_if<ShaderComputeInputInfo>(&record.input);
		if (record.stage != ShaderType::Compute || input == nullptr || record.code_hash != hash || record.back_hash != 0 ||
		    record.function_code != function_code || record.generic_graphics ||
		    record.user_data_count != user_data.size() || !SameComputeHeader(*input, info)) {
			continue;
		}
		const auto group    = add_group(record.runtime_buffers, record.runtime_samplers);
		group->from_records = true;
		group->records.push_back(record);
	}
	if (groups.empty()) groups.emplace_back();
	info.dispatch_thread_dimensions = false;
	info.dispatch_indirect_threads  = false;
	info.async_compute              = false;
	for (size_t index = 0; index < groups.size(); ++index) {
		const auto group                    = groups[index];
		options.runtime_buffer_descriptors  = group.runtime_buffers;
		options.runtime_sampler_descriptors = group.runtime_samplers;
		std::vector<ComputeRecipeVariant> variants;
		bool                              indirect_buffers  = false;
		bool                              indirect_samplers = false;
		bool                              tracking_complete = false;
		if (!Common::Fallback::Run("incompatible compute descriptor mode", "PrepareComputeModules", hash, index, true, [&] {
			    const auto translated = ShaderRecompiler::TranslateProgram(decoded, options);
			    const auto plan       = ShaderRecompiler::IR::ExtractResourcePlan(translated.program);
			    tracking_complete     = plan.resource_tracking_complete;
			    if (!tracking_complete) return;
			    indirect_buffers      = ShaderRecompiler::IR::HasIndirectBuffers(plan);
			    indirect_samplers     = ShaderRecompiler::IR::HasIndirectSamplers(plan);
			    variants              = SynthesizeComputeVariants(info, translated.program, plan, group.records);
		    })) {
			if (ShaderRecompiler::IR::TakeRuntimeSamplerStop() && !group.runtime_samplers) {
				add_group(group.runtime_buffers, true);
			}
			prepared.refusal = "translation";
			continue;
		}
		static_cast<void>(ShaderRecompiler::IR::TakeRuntimeSamplerStop());
		if (!tracking_complete) {
			if (prepared.refusal.empty()) prepared.refusal = "resource_tracking_incomplete";
			continue;
		}
		if (indirect_buffers && !group.runtime_buffers) add_group(true, group.runtime_samplers);
		if (indirect_samplers && !group.runtime_samplers) add_group(group.runtime_buffers, true);
		for (auto& variant: variants) {
			ManifestModule module {.stage            = ShaderType::Compute,
			                       .code_hash        = hash,
			                       .user_data_count  = static_cast<uint32_t>(user_data.size()),
			                       .push_data_cursor = 0u,
			                       .runtime_buffers  = group.runtime_buffers,
			                       .runtime_samplers = group.runtime_samplers,
			                       .input            = variant.input,
			                       .specialization   = std::move(variant.specialization)};
			module.function_code = function_code;
			std::vector<uint32_t> state;
			BuildStageStaticKey(variant.input, state);
			if (!identities.insert(ManifestModuleIdentity(module, state)).second) continue;
			prepared.modules.push_back(std::move(module));
			prepared.recorded.push_back(group.from_records ? 1u : 0u);
		}
	}
}

}

PreparedComputeRecipe PrepareComputeModules(uint64_t hash, std::span<const uint32_t> code, const ComputeHeader& header,
                                            std::span<const ManifestModule>            recorded,
                                            std::span<const std::span<const uint32_t>> functions) {
	PreparedComputeRecipe prepared;
	auto                  info = ComputeHeaderInput(header);
	const std::vector<uint32_t> user_data(info.workgroup_register);
	ShaderRecompiler::CompileOptions options;
	options.wave_size          = info.wave_size;
	options.shader_hash        = hash;
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &info;
	auto source = ShaderRecompiler::PrepareShaderSource(code, options);
	std::vector<std::vector<uint32_t>> function_codes(1);
	if (source.HasCalls() || source.unsupported_call_pc != UINT32_MAX || source.decoded.has_swap_pc) {
		prepared.refusal = source.expand_calls ? "calls:memory-target"
		                   : source.calls.empty() ? "calls:unresolved-target"
		                                          : "calls:user-data-target";
		if (source.expand_calls || source.calls.empty() || source.unsupported_call_pc != UINT32_MAX) return prepared;
		if (!ShaderRecompiler::CallFunctionCodes(source, functions, MaxCallerFunctionCodes, function_codes)) {
			prepared.refusal = "calls:too-many-callee-combinations";
			return prepared;
		}
		if (function_codes.empty()) {
			if (!functions.empty()) prepared.refusal = "calls:no-linkable-callee";
			return prepared;
		}
	}
	std::unordered_set<uint64_t> identities;
	for (const auto& function_code: function_codes) {
		const auto* decoded = &source.decoded;
		if (!function_code.empty()) {
			if (!ShaderRecompiler::LinkShaderSource(source, function_code)) continue;
			decoded = &source.linked->decoded;
		}
		PrepareLinkedModules(hash, *decoded, function_code, info, options, user_data, recorded, identities, prepared);
	}
	if (!prepared.modules.empty()) prepared.refusal.clear();
	return prepared;
}

}
