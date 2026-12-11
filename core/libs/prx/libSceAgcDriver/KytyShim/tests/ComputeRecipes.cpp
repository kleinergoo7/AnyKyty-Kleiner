#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/Serialize.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

constexpr std::array<uint32_t, 7> FormattedWords {
    0x34020082u, 0xe0001000u, 0x80000201u, 0xbf8c0000u, 0xe0701000u, 0x80010201u, 0xbf810000u,
};

constexpr std::array<uint32_t, 2> QueueDependentWords {
    0xb9031818u, 0xbf810000u,
};

int g_failures = 0;

void Check(bool condition, const char* what) {
	if (condition) return;
	std::fprintf(stderr, "FAILED: %s\n", what);
	++g_failures;
}

ShaderComputeInputInfo BaseComputeInput() {
	ShaderComputeInputInfo info {};
	info.wave_size          = 64;
	info.host_subgroup_size = 32;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	info.workgroup_register = 8;
	info.group_id[0]        = true;
	return info;
}

void CheckFormattedBufferAndAsyncGating() {
	const auto                    base_input = BaseComputeInput();
	const std::vector<uint32_t>     user_data(base_input.workgroup_register, 0u);
	const std::vector<uint32_t>     code(FormattedWords.begin(), FormattedWords.end());
	auto                            input = base_input;
	Recompiler::CompileOptions      options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = input.wave_size;
	options.shader_hash        = 0x1111u;
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &input;

	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	Check(!translated.program.info.reads_queue_id, "formatted buffer shader does not read the queue id");
	const auto plan = IR::ExtractResourcePlan(translated.program);

	const auto fallback = SynthesizeComputeVariants(base_input, translated.program, plan, {});
	Check(!fallback.empty(), "fallback generates formatted buffer variants");
	Check(std::ranges::none_of(fallback, [](const ComputeRecipeVariant& v) { return v.input.async_compute; }),
	      "synthesized variants carry no queue");

	constexpr auto live_format = IR::RuntimeBufferAddressing | IR::RuntimeBufferFormat;
	Check(fallback.size() == 1u, "a formatted buffer read at run time needs one synthesized variant, not one per format");
	Check(std::ranges::all_of(fallback, [&](const ComputeRecipeVariant& v) {
		      return v.specialization.buffers.size() == 2u &&
		             (v.specialization.buffers[0].packed_stride & live_format) == live_format &&
		             v.specialization.buffers[0].descriptor_format == Prospero::BufferFormat::kInvalid;
	      }),
	      "synthesized variants read the formatted buffer's format at run time");
	Check(std::ranges::all_of(fallback, [](const ComputeRecipeVariant& v) {
		      return !v.input.dispatch_thread_dimensions && !v.input.dispatch_indirect_threads;
	      }),
	      "a synthesized variant carries no dispatch mode");
	if (!fallback.empty()) {
		auto recorded       = fallback.front().specialization;
		recorded.buffers[0] = {.packed_stride = 4u, .descriptor_format = Prospero::BufferFormat::k32UInt};
		IR::NormalizeComputeRecipe(plan, recorded);
		IR::ReadStridesAtRunTime(plan, recorded);
		Check(recorded == fallback.front().specialization, "an old recipe of another format normalizes to the synthesized variant");
	}

	for (size_t i = 0; i < fallback.size(); ++i) {
		auto v_input               = fallback[i].input;
		options.input_info.compute = &v_input;
		auto       retranslated    = Recompiler::TranslateProgram(source.decoded, options);
		const auto compiled        = Recompiler::CompileProgram(std::move(retranslated), options, fallback[i].specialization);
		Check(!compiled.spirv.empty() && compiled.spirv[0] == 0x07230203u, "fallback variant compiles to SPIR-V");
	}
}

void CheckDonorSignaturesAndRejections() {
	const auto                    base_input = BaseComputeInput();
	const std::vector<uint32_t>     user_data(base_input.workgroup_register, 0u);
	const std::vector<uint32_t>     code(FormattedWords.begin(), FormattedWords.end());
	auto                            input = base_input;
	Recompiler::CompileOptions      options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = input.wave_size;
	options.shader_hash        = 0x2222u;
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &input;

	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto plan       = IR::ExtractResourcePlan(translated.program);

	IR::ResourceSpecialization compatible_shape;
	compatible_shape.buffers.resize(2u);
	compatible_shape.buffers[0].descriptor_format = Prospero::BufferFormat::k32UInt;
	compatible_shape.buffers[0].packed_stride     = 4u;
	compatible_shape.buffers[1].descriptor_format = Prospero::BufferFormat::kInvalid;

	auto donor_input                       = base_input;
	donor_input.dispatch_thread_dimensions = true;
	donor_input.dispatch_indirect_threads  = true;
	donor_input.async_compute              = true;

	ManifestModule compatible_donor {
	    .stage           = ShaderType::Compute,
	    .code_hash       = 0x9999u,
	    .user_data_count = 8u,
	    .input           = donor_input,
	    .specialization  = compatible_shape,
	};

	ManifestModule wrong_stage_donor {
	    .stage           = ShaderType::Pixel,
	    .code_hash       = 0x8888u,
	    .user_data_count = 8u,
	    .input           = ShaderPixelInputInfo {},
	    .specialization  = compatible_shape,
	};

	auto wrong_count_shape = compatible_shape;
	wrong_count_shape.buffers.pop_back();
	ManifestModule wrong_count_donor {
	    .stage           = ShaderType::Compute,
	    .code_hash       = 0x7777u,
	    .user_data_count = 8u,
	    .input           = base_input,
	    .specialization  = wrong_count_shape,
	};

	auto wrong_indirect_shape = compatible_shape;
	wrong_indirect_shape.buffers[0].indirect_root = 0u;
	ManifestModule wrong_indirect_donor {
	    .stage           = ShaderType::Compute,
	    .code_hash       = 0x6666u,
	    .user_data_count = 8u,
	    .input           = base_input,
	    .specialization  = wrong_indirect_shape,
	};

	const std::array<ManifestModule, 4> donors {
	    wrong_stage_donor, wrong_count_donor, wrong_indirect_donor, compatible_donor,
	};
	const auto synthesized = SynthesizeComputeVariants(base_input, translated.program, plan, donors);
	Check(synthesized.size() == 1u, "accepts only the compatible recorded recipe and rejects incompatible ones");
	if (synthesized.size() == 1u) {
		const auto& v = synthesized[0];
		Check(!v.input.dispatch_thread_dimensions && !v.input.dispatch_indirect_threads,
		      "drops the recorded dispatch mode");
		Check(!v.input.async_compute, "drops the recorded queue");
		Check((v.specialization.buffers[0].packed_stride & (IR::RuntimeBufferAddressing | IR::RuntimeBufferFormat)) ==
		              (IR::RuntimeBufferAddressing | IR::RuntimeBufferFormat) &&
		          v.specialization.buffers[0].descriptor_format == Prospero::BufferFormat::kInvalid,
		      "normalizes the recorded formatted buffer to the run-time format");

		std::vector<uint32_t> synthesized_key;
		BuildStageStaticKey(v.input, synthesized_key);
		for (const auto [dimensions, indirect]: {std::pair {false, false}, std::pair {true, false}, std::pair {true, true}}) {
			std::vector<uint32_t> expected_key;
			auto                  witness_input      = base_input;
			witness_input.dispatch_thread_dimensions = dimensions;
			witness_input.dispatch_indirect_threads  = indirect;
			BuildStageStaticKey(witness_input, expected_key);
			Check(synthesized_key == expected_key, "every dispatch mode has the synthesized static key");
		}

		PipelineManifest manifest;
		ManifestModule   entry {};
		entry.stage           = ShaderType::Compute;
		entry.code_hash       = 0x2222u;
		entry.user_data_count = 8u;
		entry.input           = v.input;
		entry.specialization  = v.specialization;
		std::get<ShaderComputeInputInfo>(entry.input).dispatch_thread_dimensions = true;
		std::get<ShaderComputeInputInfo>(entry.input).dispatch_indirect_threads  = true;
		entry.push_data_cursor = IR::PushData::NoStart;
		manifest.modules.push_back(std::move(entry));
		const auto       bytes = SaveManifest(manifest);
		PipelineManifest loaded;
		Check(LoadManifest(bytes, loaded) && loaded.modules.size() == 1u, "manifest round-trip succeeds");
		// MANIFEST-COMPUTE-REC: a compute pipeline is represented by its module
		// (M line) only; P lines are graphics pipelines and the reader rejects a
		// compute stage there. The program hash must survive without back code.
		Check(loaded.pipelines.empty(), "a compute recipe is recorded as a module, not a pipeline line");
		if (loaded.modules.size() == 1u) {
			const auto* loaded_input = std::get_if<ShaderComputeInputInfo>(&loaded.modules[0].input);
			Check(loaded_input != nullptr && !loaded_input->dispatch_thread_dimensions &&
			          !loaded_input->dispatch_indirect_threads && loaded.modules[0].push_data_cursor == 0u,
			      "a recorded dispatch mode and its push data cursor leave the loaded recipe");
			Check(loaded.modules[0].ProgramHash() == 0x2222u,
			      "a compute recipe without back code keeps its program hash across the round-trip");
		}

		// MANIFEST-COMPUTE-REC2: non-vacuous P-line check. A compute module
		// referenced by a graphics pipeline line must be dropped by the reader
		// with an unlinked note; the previous assertion only saw a manifest that
		// had no P line to begin with.
		PipelineManifest with_compute_pipeline;
		ManifestModule   compute_entry {};
		compute_entry.stage           = ShaderType::Compute;
		compute_entry.code_hash       = 0x4444u;
		compute_entry.user_data_count = 8u;
		compute_entry.input           = base_input;
		with_compute_pipeline.modules.push_back(std::move(compute_entry));
		ManifestPipeline bad_pipeline;
		bad_pipeline.stages[0] = 0u; // the compute module above
		with_compute_pipeline.pipelines.push_back(bad_pipeline);
		const auto bad_bytes = SaveManifest(with_compute_pipeline);
		PipelineManifest          bad_loaded;
		std::vector<std::string>  unlinked;
		uint32_t                  skipped = 0;
		Check(LoadManifest(bad_bytes, bad_loaded, &skipped, &unlinked), "a manifest with a compute P line loads");
		Check(bad_loaded.pipelines.empty(), "a P line linking a compute stage is dropped");
		Check(skipped == 1u, "the dropped compute P line is counted as skipped");
		Check(unlinked.size() == 1u && unlinked[0].find("stages") != std::string::npos,
		      "the dropped compute P line is reported as unlinked");
	}
}

IR::ShaderInfo TranslateQueueReader(bool async_compute, std::vector<uint32_t>& spirv) {
	auto                        input = BaseComputeInput();
	const std::vector<uint32_t> user_data(input.workgroup_register, 0u);
	const std::vector<uint32_t> code(QueueDependentWords.begin(), QueueDependentWords.end());
	input.async_compute = async_compute;
	Recompiler::CompileOptions options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = input.wave_size;
	options.shader_hash        = 0x3333u;
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &input;
	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto info       = translated.program.info;
	const auto plan       = IR::ExtractResourcePlan(translated.program);
	auto       variants   = SynthesizeComputeVariants(input, translated.program, plan, {});
	Check(variants.size() == 1u && !variants[0].input.async_compute,
	      "a queue-reading shader gets one variant whatever its queue");
	auto retranslated = Recompiler::TranslateProgram(source.decoded, options);
	spirv = variants.empty() ? std::vector<uint32_t> {}
	                         : Recompiler::CompileProgram(std::move(retranslated), options, variants[0].specialization).spirv;
	return info;
}

void CheckQueueReadsShareOneVariant() {
	std::vector<uint32_t> graphics_spirv;
	std::vector<uint32_t> async_spirv;
	const auto graphics = TranslateQueueReader(false, graphics_spirv);
	const auto async    = TranslateQueueReader(true, async_spirv);
	Check(graphics.reads_queue_id && async.reads_queue_id, "the translation records the queue read");
	Check(!graphics_spirv.empty() && graphics_spirv == async_spirv,
	      "both queues translate the queue read to the same module");

	auto graphics_input = BaseComputeInput();
	auto async_input    = graphics_input;
	async_input.async_compute = true;
	std::vector<uint32_t> graphics_key;
	std::vector<uint32_t> async_key;
	BuildStageStaticKey(graphics_input, graphics_key);
	BuildStageStaticKey(async_input, async_key);
	Check(graphics_key == async_key, "the queue is not part of the static key");

	IR::Writer writer;
	auto       stored = async;
	IR::IoAll(writer, stored);
	IR::ShaderInfo loaded;
	IR::Reader     reader {.bytes = writer.bytes};
	IR::IoAll(reader, loaded);
	Check(reader.ok && reader.bytes.empty() && loaded.reads_queue_id, "the stored module keeps its queue read");

	PipelineManifest manifest;
	for (const auto& input: {graphics_input, async_input}) {
		manifest.modules.push_back({.stage = ShaderType::Compute, .code_hash = 0x3333u, .user_data_count = 8u,
		                            .input = input, .specialization = {}});
	}
	const auto saved = SaveManifest(manifest);
	PipelineManifest loaded_manifest;
	Check(LoadManifest(saved, loaded_manifest) && loaded_manifest.modules.size() == 1u,
	      "recipes recorded on both queues save as one recipe");

	std::string old_text(saved.begin(), saved.end());
	const auto  wgr = old_text.find(" wgr=");
	const auto  end = wgr == std::string::npos ? wgr : old_text.find(' ', wgr + 1u);
	Check(end != std::string::npos && old_text.find(" async") == std::string::npos, "the saved recipe carries no queue");
	if (end == std::string::npos) return;
	old_text.insert(end, " async");
	const std::vector<uint8_t> old_bytes(old_text.begin(), old_text.end());
	PipelineManifest old_manifest;
	Check(LoadManifest(old_bytes, old_manifest) && old_manifest.modules.size() == 1u, "an old manifest with an async recipe loads");
	if (old_manifest.modules.size() != 1u || loaded_manifest.modules.size() != 1u) return;
	const auto identity = [](const ManifestModule& module) {
		std::vector<uint32_t> key;
		BuildStageStaticKey(std::get<ShaderComputeInputInfo>(module.input), key);
		return ManifestModuleIdentity(module, key);
	};
	Check(!std::get<ShaderComputeInputInfo>(old_manifest.modules.front().input).async_compute,
	      "a recipe recorded on the async queue loads without its queue");
	Check(identity(old_manifest.modules.front()) == identity(loaded_manifest.modules.front()),
	      "the async recipe loads as the graphics queue recipe");
}

}

int main() {
	CheckFormattedBufferAndAsyncGating();
	CheckDonorSignaturesAndRejections();
	CheckQueueReadsShareOneVariant();
	if (g_failures != 0) {
		std::fprintf(stderr, "%d failure(s)\n", g_failures);
		return 1;
	}
	return 0;
}
