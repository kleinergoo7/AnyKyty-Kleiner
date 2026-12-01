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
	auto shape                       = recorded;
	shape.host_subgroup_size         = header.host_subgroup_size;
	shape.async_compute              = header.async_compute;
	shape.dispatch_thread_dimensions = header.dispatch_thread_dimensions;
	shape.dispatch_indirect_threads  = header.dispatch_indirect_threads;
	std::vector<uint32_t> left;
	std::vector<uint32_t> right;
	BuildStageStaticKey(shape, left);
	BuildStageStaticKey(header, right);
	return left == right;
}

PreparedComputeRecipe PrepareComputeModules(uint64_t hash, std::span<const uint32_t> code, const ComputeHeader& header,
                                            std::span<const ManifestModule> recorded) {
	PreparedComputeRecipe prepared;
	auto                  info = ComputeHeaderInput(header);
	const std::vector<uint32_t> user_data(info.workgroup_register);
	ShaderRecompiler::CompileOptions options;
	options.wave_size          = info.wave_size;
	options.shader_hash        = hash;
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &info;
	const auto source = ShaderRecompiler::PrepareShaderSource(code, options);
	if (source.HasCalls() || source.unsupported_call_pc != UINT32_MAX || source.decoded.has_swap_pc) {
		prepared.refusal = "calls";
		return prepared;
	}
	for (const auto& inst: source.decoded.instructions) {
		if (inst.unsupported_reason.empty()) continue;
		prepared.refusal = fmt::format("unsupported instruction at 0x{:x}: {}", inst.pc, inst.unsupported_reason);
		return prepared;
	}
	struct Group {
		bool                        runtime_buffers  = false;
		bool                        runtime_samplers = false;
		bool                        dimensions       = false;
		bool                        indirect_threads = false;
		std::vector<ManifestModule> records;
	};
	std::vector<Group> groups;
	for (const auto& record: recorded) {
		const auto* input = std::get_if<ShaderComputeInputInfo>(&record.input);
		if (record.stage != ShaderType::Compute || input == nullptr || record.code_hash != hash || record.back_hash != 0 ||
		    !record.function_code.empty() || record.generic_graphics ||
		    record.user_data_count != user_data.size() || !SameComputeHeader(*input, info)) {
			continue;
		}
		auto found = std::ranges::find_if(groups, [&](const Group& group) {
			return group.runtime_buffers == record.runtime_buffers && group.runtime_samplers == record.runtime_samplers &&
			       group.dimensions == input->dispatch_thread_dimensions &&
			       group.indirect_threads == input->dispatch_indirect_threads;
		});
		if (found == groups.end()) {
			groups.push_back({.runtime_buffers  = record.runtime_buffers,
			                  .runtime_samplers = record.runtime_samplers,
			                  .dimensions       = input->dispatch_thread_dimensions,
			                  .indirect_threads = input->dispatch_indirect_threads});
			found = std::prev(groups.end());
		}
		found->records.push_back(record);
	}
	const bool from_records = !groups.empty();
	if (!from_records) groups.emplace_back();
	std::unordered_set<uint64_t> identities;
	for (size_t index = 0; index < groups.size(); ++index) {
		const auto group                = groups[index];
		info.dispatch_thread_dimensions = group.dimensions;
		info.dispatch_indirect_threads  = group.indirect_threads;
		info.async_compute              = false;
		options.runtime_buffer_descriptors  = group.runtime_buffers;
		options.runtime_sampler_descriptors = group.runtime_samplers;
		std::vector<ComputeRecipeVariant> variants;
		if (!Common::Fallback::Run("incompatible compute dispatch mode", "PrepareComputeModules", hash, index, true, [&] {
			    const auto translated = ShaderRecompiler::TranslateProgram(source.decoded, options);
			    const auto plan       = ShaderRecompiler::IR::ExtractResourcePlan(translated.program);
			    variants              = SynthesizeComputeVariants(info, translated.program, plan, group.records);
		    })) {
			const bool sampler_stop = ShaderRecompiler::IR::TakeRuntimeSamplerStop();
			if (!from_records && sampler_stop && !group.runtime_samplers) {
				auto retry             = group;
				retry.runtime_samplers = true;
				groups.push_back(std::move(retry));
			}
			prepared.refusal = "translation";
			continue;
		}
		for (auto& variant: variants) {
			ManifestModule module {.stage            = ShaderType::Compute,
			                       .code_hash        = hash,
			                       .user_data_count  = static_cast<uint32_t>(user_data.size()),
			                       .push_data_cursor = group.indirect_threads ? ShaderRecompiler::IR::PushData::NoStart : 0u,
			                       .runtime_buffers  = group.runtime_buffers,
			                       .runtime_samplers = group.runtime_samplers,
			                       .input            = variant.input,
			                       .specialization   = std::move(variant.specialization)};
			std::vector<uint32_t> state;
			BuildStageStaticKey(variant.input, state);
			if (!identities.insert(ManifestModuleIdentity(module, state)).second) continue;
			prepared.modules.push_back(std::move(module));
			prepared.recorded.push_back(from_records ? 1u : 0u);
		}
	}
	if (!prepared.modules.empty()) prepared.refusal.clear();
	return prepared;
}

}
