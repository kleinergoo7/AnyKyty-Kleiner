#include "ComputePrepare.h"

#include "common/fallback.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"

#include <xxhash.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

using namespace Libs::Graphics;

int PrepareComputeRecipe(const char* signatures) {
	struct Input {
		uint64_t hash;
		uint32_t threads[3];
		uint32_t rsrc1, rsrc2, modifier, scratch, words;
	} input {};
	static_assert(sizeof(Input) == 40);
#ifdef _WIN32
	if (_setmode(_fileno(stdin), _O_BINARY) == -1) return 64;
#endif
	if (std::fread(&input, sizeof(input), 1, stdin) != 1 || !input.words || input.words > 16 * 1024 * 1024) return 64;
	std::vector<uint32_t> code(input.words);
	if (std::fread(code.data(), sizeof(uint32_t), code.size(), stdin) != code.size() ||
	    std::fgetc(stdin) != EOF || XXH3_64bits(code.data(), code.size() * sizeof(uint32_t)) != input.hash) return 64;

	ShaderRecompiler::IR::SetComputeIndirectFloors(256, 8);
	ComputeHeader header {.rsrc1 = input.rsrc1, .rsrc2 = input.rsrc2, .modifier = input.modifier, .scratch = input.scratch};
	std::ranges::copy(input.threads, header.threads);
	std::vector<ManifestModule> recorded;
	if (signatures != nullptr) {
		std::ifstream file(signatures, std::ios::binary);
		const std::vector<uint8_t> bytes {std::istreambuf_iterator<char>(file), {}};
		PipelineManifest library;
		uint32_t skipped = 0;
		if (!LoadManifest(bytes, library, &skipped)) return 64;
		if (skipped != 0) std::fprintf(stderr, "Ignored %u incompatible signature records\n", skipped);
		if (library.modules.empty()) std::fprintf(stderr, "No readable signature record, the program is synthesized\n");
		for (auto& record: library.modules) {
			if (record.stage == ShaderType::Compute && record.code_hash == input.hash) recorded.push_back(std::move(record));
		}
	}
	const auto prepared = PrepareComputeModules(input.hash, code, header, recorded);
	if (prepared.modules.empty() && prepared.refusal != "translation") {
		std::fprintf(stderr, "Compute recipe refused: %s\n", prepared.refusal.c_str());
		return 65;
	}
	PipelineManifest manifest;
	uint32_t         dropped = 0;
	for (size_t index = 0; index < prepared.modules.size(); ++index) {
		const auto& module = prepared.modules[index];
		auto        info   = std::get<ShaderComputeInputInfo>(module.input);
		const std::vector<uint32_t> user_data(module.user_data_count);
		ShaderRecompiler::CompileOptions options;
		options.wave_size                   = info.wave_size;
		options.shader_hash                 = input.hash;
		options.dump_ir                     = false;
		options.user_data                   = user_data;
		options.input_info.compute          = &info;
		options.runtime_buffer_descriptors  = module.runtime_buffers;
		options.runtime_sampler_descriptors = module.runtime_samplers;
		ShaderRecompiler::CompileResult result;
		if (!Common::Fallback::Run("incompatible compute view signature", "PrepareComputeRecipe", input.hash, index, true, [&] {
			    const auto source = ShaderRecompiler::PrepareShaderSource(code, options);
			    auto translated   = ShaderRecompiler::TranslateProgram(source.decoded, options);
			    result = ShaderRecompiler::CompileProgram(std::move(translated), options, module.specialization,
			                                              module.push_data_cursor);
		    }) || result.spirv.empty()) {
			std::fprintf(stderr, "Compute module %zu of %016llx produced no SPIR-V\n", index,
			             static_cast<unsigned long long>(input.hash));
			++dropped;
			continue;
		}
		std::ofstream spv("compute-" + std::to_string(index) + ".spv", std::ios::binary);
		spv.write(reinterpret_cast<const char*>(result.spirv.data()), result.spirv.size() * sizeof(uint32_t));
		spv.close();
		if (!spv) return 74;
		manifest.modules.push_back(module);
	}
	if (dropped != 0) {
		std::ofstream count("compute.dropped");
		count << dropped << '\n';
		count.close();
		if (!count) return 74;
	}
	if (manifest.modules.empty()) return 66;
	const auto bytes = SaveManifest(manifest);
	std::ofstream out("compute.kpm", std::ios::binary);
	out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
	out.close();
	return out ? 0 : 74;
}
