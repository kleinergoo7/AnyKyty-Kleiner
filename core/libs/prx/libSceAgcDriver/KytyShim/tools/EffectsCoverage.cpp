#include "graphics/host_gpu/renderer/pipeline/manifestStartup.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineLibrary.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineShaderOptions.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <fmt/format.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <zstd.h>

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

namespace {

using Code = std::unordered_map<uint64_t, std::vector<uint32_t>>;

constexpr std::array<const char*, 4> PartNames {"vi", "pr", "fs", "fo"};

std::vector<uint8_t> ReadFile(const std::string& path) {
	std::ifstream in(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool ReadCode(const std::string& path, Code& code) {
	const auto store = ReadFile(path);
	if (store.size() < 8) return false;
	for (size_t at = 8; at + 16 <= store.size();) {
		uint64_t digest = 0;
		uint32_t words  = 0;
		uint32_t packed = 0;
		std::memcpy(&digest, store.data() + at, 8);
		std::memcpy(&words, store.data() + at + 8, 4);
		std::memcpy(&packed, store.data() + at + 12, 4);
		at += 16;
		if (at + packed > store.size()) return false;
		std::vector<uint32_t> text(words);
		if (ZSTD_decompress(text.data(), words * 4ull, store.data() + at, packed) != words * 4ull) return false;
		code.emplace(digest, std::move(text));
		at += packed;
	}
	return true;
}

bool Graphics(ShaderType stage) {
	return stage == ShaderType::Vertex || stage == ShaderType::Pixel || stage == ShaderType::Mesh;
}

std::string GenericRefusal(const ManifestModule& module, const Code& code) {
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
	std::visit([&](const auto& info) { options = StageCompileOptions(info, 0u); }, copy.input);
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
	} catch (const std::exception&) {
		return "translation_failed";
	}
}

uint64_t Identity(const ManifestModule& module) {
	std::vector<uint32_t> key;
	std::visit([&](const auto& input) { BuildStageStaticKey(input, key); }, module.input);
	return ManifestModuleIdentity(module, key);
}

std::map<std::string, std::string> Fields(const ManifestModule& module) {
	PipelineManifest one;
	one.modules.push_back(module);
	const auto  bytes = SaveManifest(one);
	std::string text(bytes.begin(), bytes.end());
	const auto  at = text.find("\nM ");
	std::map<std::string, std::string> fields;
	if (at == std::string::npos) return fields;
	const auto        end = text.find('\n', at + 1u);
	std::stringstream line(text.substr(at + 1u, end == std::string::npos ? std::string::npos : end - at - 1u));
	std::string       word;
	for (int index = 0; line >> word; ++index) {
		if (index < 3) continue;
		const auto equal = word.find('=');
		fields[word.substr(0, equal)] = equal == std::string::npos ? std::string() : word.substr(equal + 1u);
	}
	return fields;
}

bool ReadsSamples(const ManifestModule& module) {
	const auto* pixel = std::get_if<ShaderPixelInputInfo>(&module.input);
	return pixel != nullptr && pixel->ps_sample_shading;
}

std::string RectInputs(const ManifestModule& module) {
	const auto* pixel = std::get_if<ShaderPixelInputInfo>(&module.input);
	if (pixel == nullptr || pixel->input_num == 0) return {};
	std::string text = "|rect";
	for (uint32_t i = 0; i < pixel->input_num; ++i) text += fmt::format(":{:x}", pixel->interpolator_settings[i]);
	return text;
}

class Registry {
public:
	const ShaderModule* Of(const ManifestModule& module, uint64_t identity, bool plain) {
		const auto key   = plain ? identity ^ PlainModuleIdXor : identity;
		const auto found = m_index.find(key);
		if (found != m_index.end()) return &m_modules[found->second];
		auto& fake                          = m_modules.emplace_back();
		fake.id                             = m_modules.size();
		fake.info.stage                     = module.stage;
		fake.info.bindings.generic_graphics = module.generic_graphics;
		fake.vertex_formats.resize(ShaderVertexInputInfo::RES_MAX);
		if (ReadsSamples(module)) fake.info.info.inputs.push_back({.kind = IR::StageInputKind::SampleId});
		m_index.emplace(key, m_modules.size() - 1u);
		return &fake;
	}
	vk::PipelineLayout Layout(PipelineLibraryPart part, const std::array<const ShaderModule*, 4>& stages) {
		std::vector<uint64_t> key {static_cast<uint64_t>(part)};
		const size_t first = part == PipelineLibraryPart::FragmentShader ? 3u : 0u;
		const size_t last  = part == PipelineLibraryPart::FragmentShader ? 4u : 3u;
		for (size_t slot = first; slot < last; ++slot) key.push_back(stages[slot] != nullptr ? stages[slot]->id : 0u);
		const auto id = m_layouts.try_emplace(key, m_layouts.size() + 1u).first->second;
		return vk::PipelineLayout(reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(id)));
	}

private:
	std::deque<ShaderModule>               m_modules;
	std::unordered_map<uint64_t, size_t>   m_index;
	std::map<std::vector<uint64_t>, size_t> m_layouts;
};

struct Raster {
	uint32_t    pcp   = 0;
	bool        clip  = true;
	bool        neg   = false;
	bool        last  = false;
	uint32_t    hull  = 0;
	uint32_t    poly  = 0;
	std::string rect;
	static Raster Of(const PipelineStaticParameters& params, const std::string& rect) {
		return {.pcp  = params.patch_control_points,
		        .clip = params.depth_clip_enable,
		        .neg  = params.negative_one_to_one,
		        .last = params.provoking_vtx_last,
		        .hull = params.merged_hull,
		        .poly = static_cast<uint32_t>(params.polygon_mode),
		        .rect = rect};
	}
	[[nodiscard]] std::string Differs(const Raster& other) const {
		std::string text;
		const auto  add = [&](bool differs, const char* name) {
			if (differs) text += std::string(text.empty() ? "" : "+") + name;
		};
		add(pcp != other.pcp, pcp != 0 ? "rect-list" : "not-rect-list");
		add(!DynamicDepthClip() && clip != other.clip, "depth-clip");
		add(neg != other.neg, "clip-range");
		add(last != other.last, "provoking-vertex");
		add(hull != other.hull, "merged-hull");
		add(poly != other.poly, "polygon-mode");
		add(pcp == other.pcp && rect != other.rect, "rect-inputs");
		return text;
	}
};

struct Need {
	std::array<std::string, 4>  keys;
	std::array<bool, 4>         wanted {};
	std::array<uint64_t, 4>     identity {};
	std::array<uint32_t, 4>     stage {ManifestNoStage, ManifestNoStage, ManifestNoStage, ManifestNoStage};
	std::array<std::string, 4>  exact;
	Raster                      raster;
	GraphicsPipelineKey         key {};
};

struct Source {
	std::string                                         name;
	PipelineManifest                                    all;
	std::vector<uint32_t>                               generic_of;
	std::vector<uint64_t>                               identity;
	std::unordered_set<uint64_t>                        identities;
	std::map<std::pair<ShaderType, uint64_t>, std::vector<uint32_t>> by_program;
	std::array<std::unordered_set<std::string>, 4>     produced;
	std::unordered_map<uint64_t, std::vector<Raster>>  rasters;
	std::unordered_map<uint64_t, std::vector<GraphicsPipelineKey>> fragments;
	std::vector<std::string>                            fo_blend;
	uint32_t                                            pipelines        = 0;
	uint32_t                                            library_pipelines = 0;
	uint32_t                                            stage_libraries  = 0;
	uint32_t                                            pre_rasterization_requests = 0;
	uint32_t                                            skipped          = 0;
};

std::string FragmentOutputBlend(GraphicsPipelineKey key) {
	key.rendering = {};
	std::array<const ShaderModule*, 4> none {};
	return LibraryPartKey(PipelineLibraryPart::FragmentOutput, key, none, {});
}

Need KeysOf(Registry& registry, const PipelineManifest& all, const std::vector<uint64_t>& identity,
            const std::array<uint32_t, 4>& stages, const GraphicsPipelineKey& base, bool plain) {
	Need                               need;
	std::array<const ShaderModule*, 4> fake {};
	need.key = base;
	for (size_t slot = 0; slot < 4; ++slot) {
		need.stage[slot] = stages[slot];
		if (stages[slot] == ManifestNoStage) continue;
		need.identity[slot]     = identity[stages[slot]];
		fake[slot]              = registry.Of(all.modules[stages[slot]], identity[stages[slot]], slot == 3 && plain);
		need.key.stage_ids[slot] = fake[slot]->id;
	}
	if (!RecordedLibrariesWanted(fake)) return need;
	const auto& params = need.key.static_params;
	const auto  rect   = params.patch_control_points != 0 && fake[1] == nullptr && fake[3] != nullptr
	                         ? RectInputs(all.modules[stages[3]])
	                         : std::string();
	need.raster = Raster::Of(params, rect);
	const auto set = [&](PipelineLibraryPart part, std::string key) {
		need.keys[static_cast<size_t>(part)]   = std::move(key);
		need.wanted[static_cast<size_t>(part)] = true;
	};
	set(PipelineLibraryPart::PreRasterization,
	    LibraryPartKey(PipelineLibraryPart::PreRasterization, need.key, fake,
	                   registry.Layout(PipelineLibraryPart::PreRasterization, fake)) +
	        rect);
	set(PipelineLibraryPart::FragmentShader,
	    LibraryPartKey(PipelineLibraryPart::FragmentShader, need.key, fake,
	                   registry.Layout(PipelineLibraryPart::FragmentShader, fake)));
	if (all.modules[stages[0]].stage != ShaderType::Mesh) {
		set(PipelineLibraryPart::VertexInput,
		    LibraryPartKey(PipelineLibraryPart::VertexInput, need.key, fake, {}) +
		        (need.key.vertex_input.attribute_count != 0 ? fmt::format("|v{}", fake[0]->id) : std::string()));
	}
	set(PipelineLibraryPart::FragmentOutput, LibraryPartKey(PipelineLibraryPart::FragmentOutput, need.key, fake, {}));
	return need;
}

bool LoadSource(const std::string& name, const std::string& path, Source& source, std::vector<ManifestPipeline>* recorded) {
	PipelineManifest loaded;
	uint32_t         skipped = 0;
	if (!LoadManifest(ReadFile(path), loaded, &skipped)) {
		std::fprintf(stderr, "%s does not load\n", path.c_str());
		return false;
	}
	source.name    = name;
	source.skipped = skipped;
	std::unordered_map<uint64_t, uint32_t> module_index, pipeline_index;
	std::unordered_set<uint32_t>           mixed;
	std::vector<uint32_t>                  exact, generic;
	MergeLoadedManifest(source.all, module_index, pipeline_index, mixed, loaded, true, {}, &exact, &generic);
	source.generic_of.assign(source.all.modules.size(), ManifestNoStage);
	for (size_t i = 0; i < exact.size(); ++i) source.generic_of[exact[i]] = generic[i];
	source.identity.resize(source.all.modules.size());
	for (uint32_t i = 0; i < source.all.modules.size(); ++i) {
		const auto& module = source.all.modules[i];
		source.identity[i] = Identity(module);
		source.identities.insert(source.identity[i]);
		source.by_program[{module.stage, module.ProgramHash()}].push_back(i);
	}
	if (recorded != nullptr) *recorded = loaded.pipelines;
	return true;
}

void Produce(Registry& registry, Source& source, const std::vector<int8_t>* accepted, const std::vector<uint32_t>* served) {
	std::vector<GraphicsPipelineKey> state_keys;
	for (const auto& pipeline: source.all.pipelines) {
		if (pipeline.stages[0] == ManifestNoStage || !Graphics(source.all.modules[pipeline.stages[0]].stage)) continue;
		bool refused = false;
		for (const auto stage: pipeline.stages) {
			refused |= stage != ManifestNoStage && accepted != nullptr && (*accepted)[stage] == 0;
		}
		if (refused) continue;
		if (pipeline.pre_rasterization_library) {
			const auto need = KeysOf(registry, source.all, source.identity, pipeline.stages, pipeline.key, false);
			const auto pr   = static_cast<size_t>(PipelineLibraryPart::PreRasterization);
			if (!need.wanted[pr]) continue;
			source.produced[pr].insert(need.keys[pr]);
			source.rasters[need.identity[0]].push_back(need.raster);
			++source.pre_rasterization_requests;
			continue;
		}
		++source.pipelines;
		const auto stages = served == nullptr ? pipeline.stages
		                                      : GenericStageUpgrade(pipeline.stages, *served, [&](uint32_t generic) {
			                                        return accepted == nullptr || (*accepted)[generic] == 1;
		                                        });
		const auto need = KeysOf(registry, source.all, source.identity, stages, pipeline.key, pipeline.plain_pixel);
		if (!need.wanted[static_cast<size_t>(PipelineLibraryPart::PreRasterization)]) continue;
		++source.library_pipelines;
		for (size_t part = 0; part < 4; ++part) {
			if (need.wanted[part]) source.produced[part].insert(need.keys[part]);
		}
		source.rasters[need.identity[0]].push_back(need.raster);
		source.fragments[need.identity[3]].push_back(need.key);
		source.fo_blend.push_back(FragmentOutputBlend(need.key));
		if (pipeline.key.static_params.patch_control_points == 0 && pipeline.stages[1] == ManifestNoStage)
			state_keys.push_back(pipeline.key);
	}
	std::ranges::sort(source.fo_blend);
	source.fo_blend.erase(std::unique(source.fo_blend.begin(), source.fo_blend.end()), source.fo_blend.end());
	const auto states = ChooseStageLibraryStates(state_keys);
	for (const auto& state: states.fragment) {
		const std::array<const ShaderModule*, 4> none {};
		source.produced[static_cast<size_t>(PipelineLibraryPart::FragmentShader)].insert(
		    LibraryPartKey(PipelineLibraryPart::FragmentShader, state, none,
		                   registry.Layout(PipelineLibraryPart::FragmentShader, none)));
		source.fragments[0].push_back(state);
		++source.stage_libraries;
	}
	for (uint32_t i = 0; i < source.all.modules.size(); ++i) {
		const auto& module = source.all.modules[i];
		if (!module.generic_graphics || !Graphics(module.stage)) continue;
		if (accepted != nullptr && (*accepted)[i] == 0) continue;
		const bool pixel = module.stage == ShaderType::Pixel;
		for (const bool plain: pixel ? std::vector<bool> {false, true} : std::vector<bool> {false}) {
			for (const auto& state: pixel ? states.fragment : states.pre_rasterization) {
				std::array<uint32_t, 4> stages {ManifestNoStage, ManifestNoStage, ManifestNoStage, ManifestNoStage};
				stages[pixel ? 3u : 0u] = i;
				std::array<const ShaderModule*, 4> fake {};
				auto                               key = state;
				const auto                         slot = pixel ? 3u : 0u;
				fake[slot]          = registry.Of(module, source.identity[i], plain);
				key.stage_ids[slot] = fake[slot]->id;
				const auto part = pixel ? PipelineLibraryPart::FragmentShader : PipelineLibraryPart::PreRasterization;
				source.produced[static_cast<size_t>(part)].insert(
				    LibraryPartKey(part, key, fake, registry.Layout(part, fake)));
				if (pixel) {
					source.fragments[source.identity[i]].push_back(key);
				} else {
					source.rasters[source.identity[i]].push_back(Raster::Of(key.static_params, {}));
				}
				++source.stage_libraries;
			}
		}
	}
}

std::string ModuleReason(const Source& source, const ManifestModule& wanted) {
	const auto found = source.by_program.find({wanted.stage, wanted.ProgramHash()});
	if (found == source.by_program.end()) return "program-absent";
	const auto           target = Fields(wanted);
	std::set<std::string> best;
	bool                  first = true;
	for (const auto index: found->second) {
		const auto& module = source.all.modules[index];
		if (!module.generic_graphics) continue;
		const auto            fields = Fields(module);
		std::set<std::string> differ;
		for (const auto& [key, value]: target) {
			const auto other = fields.find(key);
			if (other == fields.end() || other->second != value) differ.insert(key);
		}
		for (const auto& [key, value]: fields) {
			if (!target.contains(key)) differ.insert(key);
		}
		if (first || differ.size() < best.size()) {
			best  = std::move(differ);
			first = false;
		}
	}
	if (first) return "no-generic-module";
	std::string text = "module:";
	size_t      shown = 0;
	for (const auto& key: best) {
		if (shown++ == 3) {
			text += "+more";
			break;
		}
		text += (shown > 1 ? "+" : "") + key;
	}
	return text;
}

std::string MissReason(const Source& source, const PipelineManifest& recorded, const Need& need, size_t part) {
	const auto pr = static_cast<size_t>(PipelineLibraryPart::PreRasterization);
	const auto fs = static_cast<size_t>(PipelineLibraryPart::FragmentShader);
	if (part == pr || part == fs) {
		const std::vector<size_t> slots = part == pr ? std::vector<size_t> {0, 1, 2} : std::vector<size_t> {3};
		for (const auto slot: slots) {
			if (need.stage[slot] == ManifestNoStage) continue;
			if (!need.exact[slot].empty()) return need.exact[slot];
			if (!source.identities.contains(need.identity[slot])) {
				return std::string(slot == 3 ? "pixel " : "vertex ") + ModuleReason(source, recorded.modules[need.stage[slot]]);
			}
		}
		if (part == pr) {
			const auto found = source.rasters.find(need.identity[0]);
			if (found == source.rasters.end()) return "state:no-pre-rasterization-library";
			std::string best;
			for (const auto& raster: found->second) {
				const auto differs = need.raster.Differs(raster);
				if (best.empty() || std::ranges::count(differs, '+') < std::ranges::count(best, '+')) best = differs;
			}
			return "state:" + (best.empty() ? std::string("layout") : best);
		}
		return source.fragments.contains(need.identity[3]) ? "state:multisample-or-plain" : "state:no-fragment-library";
	}
	if (source.library_pipelines == 0) return "no-pipeline-state";
	if (part == static_cast<size_t>(PipelineLibraryPart::FragmentOutput)) {
		return std::ranges::binary_search(source.fo_blend, FragmentOutputBlend(need.key)) ? "attachment-formats"
		                                                                                   : "blend-mask-or-samples";
	}
	return "vertex-input-or-topology";
}

}

int RunEffectsCoverage(int argc, char** argv) {
	if (argc < 4) {
		std::fprintf(stderr, "usage: kyty_graphics_bench --effects-coverage CODE RECORDED.kpm [--source NAME=FILE.kpm]... "
		                     "[--threads N] [--no-translate] [--static-depth-clip] [--list N]\n");
		return 2;
	}
	std::vector<std::pair<std::string, std::string>> sources;
	uint32_t                                         threads   = 6;
	bool                                             translate = true;
	bool                                             dynamic_clip = true;
	size_t                                           list      = 0;
	for (int i = 4; i < argc; ++i) {
		const std::string_view arg = argv[i];
		if (arg == "--source" && i + 1 < argc) {
			const std::string value = argv[++i];
			const auto        equal = value.find('=');
			if (equal == std::string::npos) return 2;
			sources.emplace_back(value.substr(0, equal), value.substr(equal + 1u));
		} else if (arg == "--threads" && i + 1 < argc) {
			threads = static_cast<uint32_t>(std::stoul(argv[++i]));
		} else if (arg == "--no-translate") {
			translate = false;
		} else if (arg == "--static-depth-clip") {
			dynamic_clip = false;
		} else if (arg == "--list" && i + 1 < argc) {
			list = std::stoul(argv[++i]);
		} else {
			return 2;
		}
	}
	IR::ConfigureRecompiler();
	SetDynamicDepthClip(dynamic_clip);
	Code code;
	if (!ReadCode(argv[2], code)) {
		std::fprintf(stderr, "%s: unreadable code store\n", argv[2]);
		return 3;
	}
	Registry                      registry;
	Source                        recorded;
	std::vector<ManifestPipeline> recorded_pipelines;
	if (!LoadSource("recorded", argv[3], recorded, &recorded_pipelines)) return 3;

	std::vector<int8_t>      accepted(recorded.all.modules.size(), 1);
	std::vector<std::string> refusal(recorded.all.modules.size());
	if (translate) {
		std::vector<uint32_t> generic;
		for (uint32_t i = 0; i < recorded.all.modules.size(); ++i) {
			if (recorded.all.modules[i].generic_graphics && Graphics(recorded.all.modules[i].stage)) generic.push_back(i);
		}
		std::atomic<size_t>      next {0};
		std::vector<std::thread> workers;
		for (uint32_t t = 0; t < std::max(threads, 1u); ++t) {
			workers.emplace_back([&] {
				for (size_t n = next++; n < generic.size(); n = next++) {
					refusal[generic[n]]  = GenericRefusal(recorded.all.modules[generic[n]], code);
					accepted[generic[n]] = refusal[generic[n]].empty() ? 1 : 0;
				}
			});
		}
		for (auto& worker: workers) worker.join();
	}
	std::vector<uint32_t> served(recorded.generic_of.size(), ManifestNoStage);
	for (uint32_t i = 0; i < served.size(); ++i) {
		if (ManifestServedByGenericForm(recorded.all.modules[i])) served[i] = recorded.generic_of[i];
	}

	std::vector<Need>                needs;
	std::unordered_set<uint64_t>     seen;
	uint32_t                         graphics = 0, whole = 0, refused_generic = 0;
	std::map<std::string, uint32_t>  whole_causes;
	for (const auto& pipeline: recorded_pipelines) {
		if (pipeline.stages[0] == ManifestNoStage || !Graphics(recorded.all.modules[pipeline.stages[0]].stage) ||
		    pipeline.pre_rasterization_library) continue;
		if (!seen.insert(ManifestPipelineIdentity(pipeline)).second) continue;
		++graphics;
		bool refused = false;
		for (const auto stage: pipeline.stages) refused |= stage != ManifestNoStage && accepted[stage] == 0;
		if (refused) {
			++refused_generic;
			continue;
		}
		const auto stages = GenericStageUpgrade(pipeline.stages, served, [&](uint32_t generic) { return accepted[generic] == 1; });
		auto need = KeysOf(registry, recorded.all, recorded.identity, stages, pipeline.key, pipeline.plain_pixel);
		if (!need.wanted[static_cast<size_t>(PipelineLibraryPart::PreRasterization)]) {
			++whole;
			const auto generic = recorded.generic_of[stages[0]];
			whole_causes[generic == ManifestNoStage ? std::string("no generic form")
			             : !ManifestServedByGenericForm(recorded.all.modules[stages[0]])
			                 ? std::string("run-time sampler or buffer recipe")
			                 : "generic refused: " + refusal[generic]]++;
			continue;
		}
		for (size_t slot = 0; slot < 4; ++slot) {
			const auto stage = stages[slot];
			if (stage == ManifestNoStage || recorded.all.modules[stage].generic_graphics) continue;
			const auto generic = recorded.generic_of[stage];
			need.exact[slot] = generic == ManifestNoStage ? "exact-stage:no-generic-form"
			                   : !ManifestServedByGenericForm(recorded.all.modules[stage])
			                       ? "exact-stage:run-time-sampler-or-buffer"
			                       : "exact-stage:generic-refused";
		}
		needs.push_back(std::move(need));
	}

	std::vector<Source> columns(sources.size());
	for (size_t i = 0; i < sources.size(); ++i) {
		if (!LoadSource(sources[i].first, sources[i].second, columns[i], nullptr)) return 3;
		const bool same = sources[i].second == argv[3];
		Produce(registry, columns[i], same && translate ? &accepted : nullptr, same ? &served : nullptr);
	}

	std::printf("recorded %s: %zu modules after the startup merge, %u graphics pipelines; %u use pipeline libraries, "
	            "%u are built whole, %u have a refused generic stage%s; depth clip %s\n",
	            argv[3], recorded.all.modules.size(), graphics, static_cast<uint32_t>(needs.size()), whole,
	            refused_generic, translate ? "" : " (generic forms not translated, all assumed accepted)",
	            dynamic_clip ? "dynamic" : "static");
	for (const auto& [cause, count]: whole_causes) std::printf("  built whole, %s: %u\n", cause.c_str(), count);
	for (const auto& column: columns) {
		std::printf("source %s: %zu modules, %u graphics pipeline states (%u with libraries), %u stage libraries, %u "
		            "pre-rasterization requests, %u records left out; produced vi %zu pr %zu fs %zu fo %zu\n",
		            column.name.c_str(), column.all.modules.size(), column.pipelines, column.library_pipelines,
		            column.stage_libraries, column.pre_rasterization_requests, column.skipped, column.produced[0].size(),
		            column.produced[1].size(), column.produced[2].size(), column.produced[3].size());
	}
	std::printf("\n%-4s %8s", "part", "needed");
	for (const auto& column: columns) std::printf(" | %22s", column.name.c_str());
	std::printf("\n%-4s %8s", "", "keys");
	for (size_t i = 0; i < columns.size(); ++i) std::printf(" | %7s %7s %6s", "hits", "misses", "unused");
	std::printf("\n");
	std::vector<std::array<std::map<std::string, uint32_t>, 4>> reasons(columns.size());
	std::vector<std::array<std::vector<std::string>, 4>>         listed(columns.size());
	for (size_t part = 0; part < 4; ++part) {
		std::map<std::string, const Need*> wanted;
		for (const auto& need: needs) {
			if (need.wanted[part]) wanted.try_emplace(need.keys[part], &need);
		}
		std::printf("%-4s %8zu", PartNames[part], wanted.size());
		for (size_t c = 0; c < columns.size(); ++c) {
			const auto& column = columns[c];
			uint32_t    hits   = 0;
			for (const auto& [key, need]: wanted) {
				if (column.produced[part].contains(key)) {
					++hits;
					continue;
				}
				const auto reason = MissReason(column, recorded.all, *need, part);
				++reasons[c][part][reason];
				if (listed[c][part].size() < list) {
					const auto hash = [&](size_t slot) {
						return static_cast<unsigned long long>(
						    need->stage[slot] != ManifestNoStage ? recorded.all.modules[need->stage[slot]].ProgramHash() : 0u);
					};
					listed[c][part].push_back(fmt::format("    v={:016x} p={:016x} {}", hash(0), hash(3), reason));
				}
			}
			size_t unused = 0;
			for (const auto& key: column.produced[part]) unused += !wanted.contains(key);
			std::printf(" | %7u %7zu %6zu", hits, wanted.size() - hits, unused);
		}
		std::printf("\n");
	}
	std::printf("\n%-24s %8s", "recorded pipelines with", "count");
	for (const auto& column: columns) std::printf(" | %12s", column.name.c_str());
	std::printf("\n");
	const auto covered = [&](const Source& column, const Need& need, const std::vector<PipelineLibraryPart>& parts) {
		return std::ranges::all_of(parts, [&](PipelineLibraryPart part) {
			const auto index = static_cast<size_t>(part);
			return !need.wanted[index] || column.produced[index].contains(need.keys[index]);
		});
	};
	const std::vector<std::pair<const char*, std::vector<PipelineLibraryPart>>> groups {
	    {"pr and fs ready", {PipelineLibraryPart::PreRasterization, PipelineLibraryPart::FragmentShader}},
	    {"all four parts ready",
	     {PipelineLibraryPart::VertexInput, PipelineLibraryPart::PreRasterization, PipelineLibraryPart::FragmentShader,
	      PipelineLibraryPart::FragmentOutput}}};
	for (const auto& [label, parts]: groups) {
		std::printf("%-24s %8zu", label, needs.size());
		for (const auto& column: columns) {
			const auto count = std::ranges::count_if(needs, [&](const Need& need) { return covered(column, need, parts); });
			std::printf(" | %12zd", count);
		}
		std::printf("\n");
	}
	for (size_t c = 0; c < columns.size(); ++c) {
		std::printf("\nmisses of %s by reason (distinct keys):\n", columns[c].name.c_str());
		for (size_t part = 0; part < 4; ++part) {
			std::vector<std::pair<uint32_t, std::string>> ranked;
			for (const auto& [reason, count]: reasons[c][part]) ranked.emplace_back(count, reason);
			std::ranges::sort(ranked, std::greater {});
			for (const auto& [count, reason]: ranked) std::printf("  %s %7u %s\n", PartNames[part], count, reason.c_str());
			for (const auto& line: listed[c][part]) std::puts(line.c_str());
		}
	}
	return 0;
}
