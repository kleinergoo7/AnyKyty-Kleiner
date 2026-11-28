#include "graphics/host_gpu/renderer/pipeline/manifestStartup.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineLibrary.h"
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
#include <string>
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

}

int main(int argc, char** argv) {
	bool                     all_generic_only = false;
	bool                     gate             = false;
	size_t                   list             = 0;
	std::vector<std::string> logs;
	std::vector<std::string> sessions;
	std::vector<std::string> paths;
	for (int i = 1; i < argc; ++i) {
		if (std::strcmp(argv[i], "--all-generic-only") == 0) all_generic_only = true;
		else if (std::strcmp(argv[i], "--gate") == 0) gate = true;
		else if (std::strcmp(argv[i], "--list") == 0 && i + 1 < argc) list = std::stoul(argv[++i]);
		else if (std::strcmp(argv[i], "--log") == 0 && i + 1 < argc) logs.emplace_back(argv[++i]);
		else if (std::strcmp(argv[i], "--session") == 0 && i + 1 < argc) sessions.emplace_back(argv[++i]);
		else paths.emplace_back(argv[i]);
	}
	if (paths.size() < 2) {
		std::fprintf(stderr, "usage: kyty_graphics_bench <store.code> <manifest.kpm>... [--all-generic-only] [--gate] "
		                     "[--list N] [--log stderr.log]... [--session recorded.kpm]...\n");
		return 2;
	}
	const auto store = ReadAll(paths.front().c_str());
	std::unordered_map<uint64_t, std::vector<uint32_t>> code;
	for (size_t at = 8; at + 16 <= store.size();) {
		uint64_t digest = 0;
		uint32_t words  = 0;
		uint32_t packed = 0;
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

	PipelineManifest                       all;
	std::unordered_map<uint64_t, uint32_t> module_index;
	std::unordered_map<uint64_t, uint32_t> pipeline_index;
	std::unordered_set<uint32_t>           mixed_float_modes;
	std::vector<uint32_t>                  generic_of;
	std::vector<ManifestPipeline>          recorded;
	std::unordered_set<uint64_t>           recorded_ids;
	for (size_t file = 1; file < paths.size(); ++file) {
		PipelineManifest         loaded;
		uint32_t                 skipped = 0;
		std::vector<std::string> unlinked;
		if (!LoadManifest(ReadAll(paths[file].c_str()), loaded, &skipped, &unlinked)) {
			std::fprintf(stderr, "%s does not load\n", paths[file].c_str());
			return 3;
		}
		std::printf("manifest %s: %zu modules, %zu pipelines, %u records left out, %zu unlinked pipelines\n",
		            paths[file].c_str(), loaded.modules.size(), loaded.pipelines.size(), skipped, unlinked.size());
		std::vector<uint32_t> exact, generic;
		MergeLoadedManifest(all, module_index, pipeline_index, mixed_float_modes, loaded, true, {}, &exact, &generic);
		generic_of.resize(all.modules.size(), ManifestNoStage);
		for (size_t i = 0; i < exact.size(); ++i) generic_of[exact[i]] = generic[i];
		for (const auto& pipeline: loaded.pipelines) {
			if (recorded_ids.insert(ManifestPipelineIdentity(pipeline)).second) recorded.push_back(pipeline);
		}
	}
	generic_of.resize(all.modules.size(), ManifestNoStage);

	std::vector<int8_t>             accepted(all.modules.size(), -1);
	std::map<std::string, uint32_t> refusal_counts;
	for (uint32_t i = 0; i < all.modules.size(); ++i) {
		const auto& module = all.modules[i];
		if (!Graphics(module.stage) || !module.generic_graphics) continue;
		const auto reason = Refusal(module, code);
		accepted[i]       = reason.empty() ? 1 : 0;
		refusal_counts[reason.empty() ? "accepted" : reason]++;
	}
	const auto generic_stage = [&](uint32_t index) {
		return index != ManifestNoStage && all.modules[index].generic_graphics;
	};

	std::unordered_set<uint64_t> prepared;
	uint32_t                     skipped_refused = 0, skipped_mixed = 0, candidates = 0;
	for (const auto& pipeline: all.pipelines) {
		const auto id        = ManifestPipelineIdentity(pipeline);
		const bool candidate = !recorded_ids.contains(id);
		candidates += candidate;
		bool refused = false, all_generic = true;
		for (const auto stage: pipeline.stages) {
			if (stage == ManifestNoStage) continue;
			refused |= generic_stage(stage) && accepted[stage] == 0;
			all_generic &= generic_stage(stage);
		}
		if (refused) {
			++skipped_refused;
			continue;
		}
		if (candidate && all_generic_only && !all_generic) {
			++skipped_mixed;
			continue;
		}
		prepared.insert(id);
	}

	uint32_t                               graphics = 0, gg_without_exact = 0, plain = 0;
	std::unordered_set<uint64_t>           reachable;
	std::map<std::string, uint32_t>        missing_kinds;
	std::unordered_map<uint64_t, uint32_t> missing_by_pixel;
	std::vector<std::string>               listed;
	for (const auto& pipeline: recorded) {
		if (pipeline.stages[0] == ManifestNoStage || !Graphics(all.modules[pipeline.stages[0]].stage)) continue;
		++graphics;
		plain += pipeline.plain_pixel;
		std::array<std::vector<uint32_t>, 4> options;
		bool                                 has_gg = false;
		for (size_t slot = 0; slot < 4; ++slot) {
			const auto stage = pipeline.stages[slot];
			if (stage == ManifestNoStage) {
				options[slot] = {ManifestNoStage};
				continue;
			}
			if (generic_stage(stage)) {
				has_gg = true;
				if (accepted[stage] != 0) options[slot].push_back(stage);
				continue;
			}
			options[slot].push_back(stage);
			const auto generic = generic_of[stage];
			if (generic != ManifestNoStage && accepted[generic] == 1) options[slot].push_back(generic);
		}
		gg_without_exact += has_gg;
		for (const auto a: options[0])
			for (const auto b: options[1])
				for (const auto c: options[2])
					for (const auto d: options[3]) {
						auto combination   = pipeline;
						combination.stages = {a, b, c, d};
						const auto id      = ManifestPipelineIdentity(combination);
						if (!reachable.insert(id).second || prepared.contains(id)) continue;
						uint32_t generic_stages = 0, present = 0;
						for (const auto stage: combination.stages) {
							present += stage != ManifestNoStage;
							generic_stages += generic_stage(stage);
						}
						const bool linkable = a != ManifestNoStage && d != ManifestNoStage;
						const auto kind = std::string(generic_stages == present ? "all-generic" : generic_stages ? "mixed" : "exact") +
						                  (linkable ? "" : " whole-no-pixel");
						missing_kinds[kind]++;
						if (d != ManifestNoStage) missing_by_pixel[all.modules[d].ProgramHash()]++;
						if (listed.size() < list) {
							char line[160];
							std::snprintf(line, sizeof(line), "  %s v=%016llx p=%016llx", kind.c_str(),
							              static_cast<unsigned long long>(all.modules[a].ProgramHash()),
							              static_cast<unsigned long long>(d != ManifestNoStage ? all.modules[d].ProgramHash() : 0u));
							listed.emplace_back(line);
						}
					}
	}

	uint32_t missing = 0;
	for (const auto& [kind, value]: missing_kinds) missing += value;
	std::printf("merged as the startup does: %zu modules, %zu pipelines (%u derived)\n", all.modules.size(),
	            all.pipelines.size(), candidates);
	std::printf("generic graphics modules translated: %u\n", [&] {
		uint32_t total = 0;
		for (const auto& [reason, value]: refusal_counts) total += value;
		return total;
	}());
	for (const auto& [reason, value]: refusal_counts) std::printf("  %-40s %u\n", reason.c_str(), value);
	std::printf("recorded graphics pipelines: %u (%u plain, %u with a recorded generic stage and no exact fallback "
	            "in that record)\n",
	            graphics, plain, gg_without_exact);
	std::printf("pipelines left out of the prepared set: %u with a refused generic stage, %u derived mixed pipelines "
	            "dropped by --all-generic-only\n",
	            skipped_refused, skipped_mixed);
	std::printf("stage-form combinations: %zu reachable, %zu prepared, %u not prepared\n", reachable.size(),
	            reachable.size() - missing, missing);
	for (const auto& [kind, value]: missing_kinds) std::printf("  %-28s %u\n", kind.c_str(), value);
	for (const auto& line: listed) std::puts(line.c_str());
	std::printf("this is a lower bound: it does not model the sampler and image budgets, specialization_does_not_fit, "
	            "mesh shading being off, module or pipeline creation failures, nor exact variants that no manifest "
	            "records yet\n");

	std::vector<ShaderModule> fake;
	const auto                modules_of = [&](const ManifestPipeline& pipeline, GraphicsPipelineKey& key) {
		if (fake.size() < all.modules.size()) {
			const auto first = fake.size();
			fake.resize(all.modules.size());
			for (size_t i = first; i < fake.size(); ++i) {
				fake[i].id                                = i + 1;
				fake[i].info.stage                        = all.modules[i].stage;
				fake[i].info.bindings.generic_graphics    = all.modules[i].generic_graphics;
			}
		}
		std::array<const ShaderModule*, 4> stages {};
		key = pipeline.key;
		for (size_t slot = 0; slot < 4; ++slot) {
			const auto stage    = pipeline.stages[slot];
			stages[slot]        = stage != ManifestNoStage ? &fake[stage] : nullptr;
			key.stage_ids[slot] = stage != ManifestNoStage ? stage + 1u : 0u;
		}
		return stages;
	};
	std::map<std::array<uint32_t, 4>, uint64_t> layouts;
	const auto layout_of = [&](const ManifestPipeline& pipeline) {
		const auto id = layouts.try_emplace(pipeline.stages, layouts.size() + 1).first->second;
		return vk::PipelineLayout(reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(id)));
	};
	std::unordered_set<GraphicsPipelineKey, PipelineCache::GraphicsPipelineKeyHash> startup_keys;
	std::unordered_set<std::string> pre_rasterization, fragment_shader;
	uint32_t                        wanting = 0;
	for (const auto& pipeline: all.pipelines) {
		if (!prepared.contains(ManifestPipelineIdentity(pipeline))) continue;
		GraphicsPipelineKey key {};
		const auto          stages = modules_of(pipeline, key);
		startup_keys.insert(key);
		if (!RecordedLibrariesWanted(stages)) continue;
		++wanting;
		const auto layout = layout_of(pipeline);
		pre_rasterization.insert(LibraryPartKey(PipelineLibraryPart::PreRasterization, key, stages, layout));
		fragment_shader.insert(LibraryPartKey(PipelineLibraryPart::FragmentShader, key, stages, layout));
	}
	std::printf("startup libraries ahead: %u generic or mixed pipelines need %zu pre-rasterization and %zu fragment "
	            "shader libraries (layout counted per stage set, an upper bound)\n",
	            wanting, pre_rasterization.size(), fragment_shader.size());
	for (const auto& path: sessions) {
		PipelineManifest loaded;
		if (!LoadManifest(ReadAll(path.c_str()), loaded)) {
			std::fprintf(stderr, "%s does not load\n", path.c_str());
			return 3;
		}
		MergeLoadedManifest(all, module_index, pipeline_index, mixed_float_modes, loaded, true, {});
		uint32_t fresh = 0, linked = 0, pr_only = 0, fs_only = 0;
		std::unordered_set<GraphicsPipelineKey, PipelineCache::GraphicsPipelineKeyHash> seen;
		for (const auto& pipeline: loaded.pipelines) {
			GraphicsPipelineKey key {};
			const auto          stages = modules_of(pipeline, key);
			if (!RecordedLibrariesWanted(stages) || startup_keys.contains(key) || !seen.insert(key).second) continue;
			++fresh;
			const auto layout = layout_of(pipeline);
			const bool pr = pre_rasterization.contains(LibraryPartKey(PipelineLibraryPart::PreRasterization, key, stages, layout));
			const bool fs = fragment_shader.contains(LibraryPartKey(PipelineLibraryPart::FragmentShader, key, stages, layout));
			linked += pr && fs;
			pr_only += pr && !fs;
			fs_only += fs && !pr;
			if (list != 0) {
				uint32_t same_vertex = 0, same_pixel = 0, same_pair = 0;
				std::string differs;
				for (const auto& other: all.pipelines) {
					if (!prepared.contains(ManifestPipelineIdentity(other))) continue;
					const bool vertex = other.stages[0] == pipeline.stages[0] && other.stages[1] == pipeline.stages[1] &&
					                    other.stages[2] == pipeline.stages[2];
					const bool pixel = other.stages[3] == pipeline.stages[3];
					same_vertex += vertex;
					same_pixel += pixel;
					if (!vertex || !pixel) continue;
					++same_pair;
					const auto& a = other.key.static_params;
					const auto& b = pipeline.key.static_params;
					if (differs.empty()) {
						if (a.negative_one_to_one != b.negative_one_to_one) differs += " clip_range";
						if (a.depth_clip_enable != b.depth_clip_enable) differs += " depth_clip";
						if (a.patch_control_points != b.patch_control_points) differs += " patch";
						if (a.merged_hull != b.merged_hull) differs += " merged_hull";
						if (a.provoking_vtx_last != b.provoking_vtx_last) differs += " provoking";
						if (a.polygon_mode != b.polygon_mode) differs += " polygon";
						if (a.samples != b.samples) differs += " samples";
						if (a.sample_shading_enable != b.sample_shading_enable) differs += " sample_shading";
						if (a.alpha_to_coverage_enable != b.alpha_to_coverage_enable) differs += " a2c";
						if (differs.empty()) differs = " none";
					}
				}
				const auto hash = [&](uint32_t stage) {
					return static_cast<unsigned long long>(stage != ManifestNoStage ? all.modules[stage].ProgramHash() : 0u);
				};
				std::printf("  state v=%016llx%s p=%016llx%s: startup pipelines with this vertex stage %u, this pixel "
				            "stage %u, both %u; first pair differs by%s; pr %d fs %d\n",
				            hash(pipeline.stages[0]), all.modules[pipeline.stages[0]].generic_graphics ? "(gg)" : "",
				            hash(pipeline.stages[3]), all.modules[pipeline.stages[3]].generic_graphics ? "(gg)" : "",
				            same_vertex, same_pixel, same_pair, differs.empty() ? " -" : differs.c_str(), pr, fs);
			}
		}
		std::printf("session %s: %u generic or mixed render states not prepared at startup; %u find both their "
		            "pre-rasterization and fragment shader libraries built at startup (a link only), %u only the "
		            "pre-rasterization one, %u only the fragment shader one, %u neither\n",
		            path.c_str(), fresh, linked, pr_only, fs_only, fresh - linked - pr_only - fs_only);
	}

	if (!logs.empty()) {
		const std::regex wait(R"(\[kyty-gpl\] stall ([0-9.]+) s (graphics-\S+) 0x([0-9a-f]{16}).* cause=(\S+))");
		const std::regex compile(R"(\[kyty-driver-pipeline\] kind=graphics .*event=compile_required)");
		for (const auto& path: logs) {
			std::ifstream in(path);
			std::map<std::string, std::pair<uint32_t, double>> causes;
			uint32_t explained = 0, library = 0, compiles = 0;
			bool     drawing  = false;
			for (std::string line; std::getline(in, line);) {
				if (line.find("[kyty-startup] first_draw") != std::string::npos) drawing = true;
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
	return gate && missing != 0 ? 1 : 0;
}
