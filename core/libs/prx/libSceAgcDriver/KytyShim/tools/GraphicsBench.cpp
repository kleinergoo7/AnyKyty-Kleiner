#include "graphics/host_gpu/renderer/pipeline/manifestStartup.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineShaderOptions.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <zstd.h>

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

namespace {

std::vector<uint8_t> ReadAll(const char* path) {
	std::ifstream in(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool Graphics(ShaderType stage) {
	return stage == ShaderType::Vertex || stage == ShaderType::Pixel || stage == ShaderType::Mesh;
}

struct ProgramKey {
	ShaderType stage = ShaderType::Vertex;
	uint64_t   code  = 0;
	uint64_t   back  = 0;
	bool       operator<(const ProgramKey& other) const {
		return std::tie(stage, code, back) < std::tie(other.stage, other.code, other.back);
	}
};

std::string Refusal(const ManifestModule& module, const std::unordered_map<uint64_t, std::vector<uint32_t>>& code) {
	const auto text = code.find(module.code_hash);
	if (text == code.end()) return "code_missing";
	std::span<const uint32_t> back;
	if (module.back_hash != 0) {
		const auto found = code.find(module.back_hash);
		if (found == code.end()) return "back_code_missing";
		back = found->second;
	}
	auto copy = module;
	if (auto* vertex = std::get_if<ShaderVertexInputInfo>(&copy.input)) {
		if (copy.stage == ShaderType::Mesh) vertex->mesh.host_subgroup_size = 32;
		if (vertex->clip_space.enabled) vertex->clip_space.half_extent[0] = vertex->clip_space.half_extent[1] = 8192.0f;
	}
	Recompiler::CompileOptions options;
	std::visit([&](const auto& info) { options = StageCompileOptions(info); }, copy.input);
	const std::vector<uint32_t> user_data(copy.user_data_count);
	options.generic_graphics = true;
	options.shader_hash      = module.ProgramHash();
	options.user_data        = user_data;
	options.back_code        = back;
	options.dump_ir          = false;
	try {
		auto source = Recompiler::PrepareShaderSource(text->second, options);
		if (source.unsupported_call_pc != UINT32_MAX || !source.calls.empty()) return "calls";
		auto        translated = Recompiler::TranslateProgram(source.decoded, options);
		const auto  plan       = IR::ExtractResourcePlan(translated.program);
		IR::ResourceSpecialization shape;
		const char* reason = "shape";
		return IR::GenericGraphicsShape(plan, shape, &reason) ? std::string() : std::string(reason);
	} catch (const std::exception& error) {
		return std::string("translation_failed");
	}
}

struct Combination {
	std::array<uint64_t, 4> stages {};
	uint64_t                state = 0;
	bool operator==(const Combination&) const = default;
};
struct CombinationHash {
	size_t operator()(const Combination& value) const noexcept {
		size_t hash = value.state;
		for (const auto stage: value.stages) hash = hash * 0x9e3779b97f4a7c15ull + stage;
		return hash;
	}
};

uint64_t StateOf(const ManifestPipeline& pipeline) {
	auto stateless   = pipeline;
	stateless.stages = {ManifestNoStage, ManifestNoStage, ManifestNoStage, ManifestNoStage};
	return ManifestPipelineIdentity(stateless);
}

}

int main(int argc, char** argv) {
	if (argc < 3) {
		std::fprintf(stderr, "usage: kyty_graphics_bench <manifest.kpm> <store.code> [--all-generic-only] [--list N] "
		                     "[--log stderr.log]...\n");
		return 2;
	}
	bool                     all_generic_only = false;
	size_t                   list             = 0;
	std::vector<std::string> logs;
	for (int i = 3; i < argc; ++i) {
		if (std::strcmp(argv[i], "--all-generic-only") == 0) all_generic_only = true;
		else if (std::strcmp(argv[i], "--list") == 0 && i + 1 < argc) list = std::stoul(argv[++i]);
		else if (std::strcmp(argv[i], "--log") == 0 && i + 1 < argc) logs.emplace_back(argv[++i]);
	}
	PipelineManifest manifest;
	uint32_t         skipped = 0;
	std::vector<std::string> unlinked;
	if (!LoadManifest(ReadAll(argv[1]), manifest, &skipped, &unlinked)) {
		std::fprintf(stderr, "the manifest does not load\n");
		return 3;
	}
	const auto store = ReadAll(argv[2]);
	std::unordered_map<uint64_t, std::vector<uint32_t>> code;
	for (size_t at = 8; at + 16 <= store.size();) {
		uint64_t digest   = 0;
		uint32_t words    = 0;
		uint32_t packed   = 0;
		std::memcpy(&digest, store.data() + at, 8);
		std::memcpy(&words, store.data() + at + 8, 4);
		std::memcpy(&packed, store.data() + at + 12, 4);
		at += 16;
		if (at + packed > store.size()) break;
		std::vector<uint32_t> text(words);
		if (ZSTD_decompress(text.data(), words * 4ull, store.data() + at, packed) == words * 4ull)
			code.emplace(digest, std::move(text));
		at += packed;
	}

	std::map<ProgramKey, std::string> refusals;
	std::map<std::string, uint32_t>   refusal_counts;
	for (const auto& module: manifest.modules) {
		if (!Graphics(module.stage) || module.generic_graphics) continue;
		const ProgramKey key {module.stage, module.code_hash, module.back_hash};
		if (refusals.contains(key)) continue;
		auto reason   = Refusal(module, code);
		refusals[key] = reason;
		refusal_counts[reason.empty() ? "accepted" : reason]++;
	}

	const auto count = static_cast<uint32_t>(manifest.modules.size());
	std::vector<uint32_t> exact(count);
	std::vector<uint32_t> generic(count, ManifestNoStage);
	std::vector<uint64_t> identity(count);
	std::vector<bool>     accepted(count, false);
	std::unordered_map<uint64_t, uint32_t> generic_index;
	std::vector<uint64_t> generic_identity;
	for (uint32_t i = 0; i < count; ++i) {
		const auto& module = manifest.modules[i];
		exact[i]           = i;
		std::vector<uint32_t> static_key;
		std::visit([&](const auto& input) { BuildStageStaticKey(input, static_key); }, module.input);
		identity[i] = ManifestModuleIdentity(module, static_key);
		if (!Graphics(module.stage)) continue;
		const auto found = refusals.find({module.stage, module.code_hash, module.back_hash});
		accepted[i]      = found == refusals.end() || found->second.empty();
		if (module.generic_graphics) {
			generic[i] = i;
			continue;
		}
		ManifestModule projected {.stage            = module.stage,
		                          .code_hash        = module.code_hash,
		                          .back_hash        = module.back_hash,
		                          .user_data_count  = module.user_data_count,
		                          .push_data_cursor = IR::PushData::GraphicsStageCursor(module.stage),
		                          .generic_graphics = true,
		                          .input            = module.input};
		std::vector<uint32_t> projected_key;
		std::visit([&](const auto& input) { BuildStageStaticKey(input, projected_key); }, projected.input);
		const auto id                 = ManifestModuleIdentity(projected, projected_key);
		const auto [slot, inserted]   = generic_index.try_emplace(id, count + static_cast<uint32_t>(generic_identity.size()));
		if (inserted) generic_identity.push_back(id);
		generic[i] = slot->second;
	}
	const auto stage_identity = [&](uint32_t index) {
		return index == ManifestNoStage ? 0u : index < count ? identity[index] : generic_identity[index - count];
	};
	const auto stage_generic = [&](uint32_t index) {
		return index != ManifestNoStage && (index >= count || manifest.modules[index].generic_graphics);
	};
	const auto stage_accepted = [&](const ManifestPipeline& pipeline, size_t slot) {
		return accepted[pipeline.stages[slot]];
	};

	std::unordered_set<Combination, CombinationHash> prepared;
	uint32_t graphics_pipelines = 0, other_pipelines = 0, tessellation = 0, plain = 0, gg_without_exact = 0;
	uint32_t projections_total = 0, projections_skipped = 0;
	for (const auto& pipeline: manifest.pipelines) {
		const auto state = StateOf(pipeline);
		bool       graphics = pipeline.stages[0] != ManifestNoStage && Graphics(manifest.modules[pipeline.stages[0]].stage);
		if (!graphics) {
			++other_pipelines;
			continue;
		}
		++graphics_pipelines;
		tessellation += pipeline.stages[1] != ManifestNoStage || pipeline.stages[2] != ManifestNoStage;
		plain += pipeline.plain_pixel;
		Combination own {.state = state};
		bool        has_gg = false;
		for (size_t slot = 0; slot < 4; ++slot) {
			own.stages[slot] = stage_identity(pipeline.stages[slot]);
			has_gg |= pipeline.stages[slot] != ManifestNoStage && manifest.modules[pipeline.stages[slot]].generic_graphics;
		}
		gg_without_exact += has_gg;
		prepared.insert(own);
		for (const auto& stages: GenericStageProjections(pipeline.stages, exact, generic)) {
			++projections_total;
			bool all = true, refused = false;
			for (size_t slot = 0; slot < 4; ++slot) {
				if (stages[slot] == ManifestNoStage) continue;
				all &= stage_generic(stages[slot]);
				refused |= stage_generic(stages[slot]) && !stage_accepted(pipeline, slot);
			}
			if (refused || (all_generic_only && !all)) {
				++projections_skipped;
				continue;
			}
			Combination candidate {.state = state};
			for (size_t slot = 0; slot < 4; ++slot) candidate.stages[slot] = stage_identity(stages[slot]);
			prepared.insert(candidate);
		}
	}

	std::unordered_set<Combination, CombinationHash> reachable;
	std::map<std::string, uint32_t>                  missing_kinds;
	std::vector<std::string>                         listed;
	std::unordered_map<uint64_t, uint32_t>           missing_by_pixel;
	for (const auto& pipeline: manifest.pipelines) {
		if (pipeline.stages[0] == ManifestNoStage || !Graphics(manifest.modules[pipeline.stages[0]].stage)) continue;
		std::array<std::vector<uint32_t>, 4> options;
		for (size_t slot = 0; slot < 4; ++slot) {
			const auto stage = pipeline.stages[slot];
			if (stage == ManifestNoStage) {
				options[slot] = {ManifestNoStage};
				continue;
			}
			if (!manifest.modules[stage].generic_graphics) options[slot].push_back(stage);
			if (accepted[stage] && generic[stage] != ManifestNoStage &&
			    std::ranges::find(options[slot], generic[stage]) == options[slot].end())
				options[slot].push_back(generic[stage]);
		}
		const auto state = StateOf(pipeline);
		for (const auto a: options[0])
			for (const auto b: options[1])
				for (const auto c: options[2])
					for (const auto d: options[3]) {
						const std::array<uint32_t, 4> stages {a, b, c, d};
						Combination combination {.state = state};
						uint32_t    generic_stages = 0, present = 0;
						for (size_t slot = 0; slot < 4; ++slot) {
							combination.stages[slot] = stage_identity(stages[slot]);
							present += stages[slot] != ManifestNoStage;
							generic_stages += stage_generic(stages[slot]);
						}
						if (!reachable.insert(combination).second || prepared.contains(combination)) continue;
						const bool linkable = stages[0] != ManifestNoStage && stages[3] != ManifestNoStage;
						const auto kind = std::string(generic_stages == present ? "all-generic" : generic_stages ? "mixed" : "exact") +
						                  (linkable ? "" : " whole-no-pixel");
						missing_kinds[kind]++;
						if (stages[3] != ManifestNoStage) missing_by_pixel[manifest.modules[pipeline.stages[3]].code_hash]++;
						if (listed.size() < list) {
							char line[160];
							std::snprintf(line, sizeof(line), "  %s v=%016llx p=%016llx", kind.c_str(),
							              (unsigned long long)manifest.modules[pipeline.stages[0]].code_hash,
							              (unsigned long long)(pipeline.stages[3] != ManifestNoStage
							                                       ? manifest.modules[pipeline.stages[3]].code_hash : 0u));
							listed.emplace_back(line);
						}
					}
	}

	uint32_t missing = 0;
	for (const auto& [kind, value]: missing_kinds) missing += value;
	std::printf("manifest: %zu modules, %zu pipelines, %u records left out, %zu unlinked pipelines\n",
	            manifest.modules.size(), manifest.pipelines.size(), skipped, unlinked.size());
	std::printf("graphics programs translated: %zu\n", refusals.size());
	for (const auto& [reason, value]: refusal_counts) std::printf("  %-40s %u\n", reason.c_str(), value);
	std::printf("pipelines: %u graphics (%u with tessellation, %u plain, %u with a recorded generic stage and no exact "
	            "fallback in that record), %u other\n",
	            graphics_pipelines, tessellation, plain, gg_without_exact, other_pipelines);
	std::printf("projections: %u derived, %u skipped (refused generic stage%s)\n", projections_total,
	            projections_skipped, all_generic_only ? " or not all-generic" : "");
	std::printf("stage-form combinations: %zu reachable, %zu prepared, %u not prepared\n", reachable.size(),
	            reachable.size() - missing, missing);
	for (const auto& [kind, value]: missing_kinds) std::printf("  %-28s %u\n", kind.c_str(), value);
	for (const auto& line: listed) std::puts(line.c_str());

	if (!logs.empty()) {
		const std::regex wait(R"(\[kyty-gpl\] stall ([0-9.]+) s (graphics-\S+) 0x([0-9a-f]{16}).* cause=(\S+))");
		const std::regex compile(R"(\[kyty-driver-pipeline\] kind=graphics .*event=compile_required)");
		for (const auto& path: logs) {
			std::ifstream in(path);
			std::map<std::string, std::pair<uint32_t, double>> causes;
			uint32_t explained = 0, library = 0, compiles = 0;
			bool     drawing  = false;
			for (std::string line; std::getline(in, line);) {
				if (line.find("[kyty-startup] first_draw") != std::string::npos ||
				    line.find("[kyty-startup] guest_entry") != std::string::npos)
					drawing = true;
				std::smatch match;
				if (drawing && std::regex_search(line, compile)) ++compiles;
				if (!std::regex_search(line, match, wait)) continue;
				auto family = match[4].str();
				family      = family.substr(0, family.find('('));
				auto& entry = causes[family];
				entry.first++;
				entry.second += std::stod(match[1].str());
				if (family.starts_with("library-missing:generic-pipeline")) {
					++library;
					explained += missing_by_pixel.contains(std::stoull(match[3].str(), nullptr, 16));
				}
			}
			std::printf("log %s: %u graphics driver compilations after the first draw\n", path.c_str(), compiles);
			for (const auto& [family, entry]: causes)
				std::printf("  %-60s %4u waits %8.1f s\n", family.c_str(), entry.first, entry.second);
			std::printf("  library-missing:generic-pipeline waits whose pixel program has an unprepared combination: "
			            "%u of %u\n", explained, library);
		}
	}
	return 0;
}
