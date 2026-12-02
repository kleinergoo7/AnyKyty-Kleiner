#include "graphics/host_gpu/renderer/pipeline/manifestStartup.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineLibrary.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineShaderOptions.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <fmt/format.h>
#include <spirv-tools/libspirv.hpp>
#include <algorithm>
#include <chrono>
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

struct GenericFit {
	std::string                refusal;
	IR::ResourcePlan           plan;
	IR::ResourceSpecialization shape;
};

struct GenericEmit {
	std::string refusal;
	size_t      words = 0;
	uint64_t    ns    = 0;
};

GenericEmit EmitGeneric(const ManifestModule& module, const Code& code, bool runtime_samplers, bool validate,
                        GenericFit* fit = nullptr);

GenericFit TranslateGeneric(const ManifestModule& module, const Code& code, bool runtime_samplers = false) {
	GenericFit fit;
	EmitGeneric(module, code, runtime_samplers, false, &fit);
	return fit;
}

GenericEmit EmitGeneric(const ManifestModule& module, const Code& code, bool runtime_samplers, bool validate, GenericFit* fit_out) {
	GenericFit  local;
	GenericFit& fit = fit_out != nullptr ? *fit_out : local;
	GenericEmit emitted;
	const auto  started = std::chrono::steady_clock::now();
	const auto  emit    = validate;
	const auto  refuse  = [&](std::string reason) {
		fit.refusal     = reason;
		emitted.refusal = std::move(reason);
		return emitted;
	};
	const auto text = code.find(module.code_hash);
	if (text == code.end()) return refuse("code_missing");
	std::span<const uint32_t> back;
	if (module.back_hash != 0) {
		const auto found = code.find(module.back_hash);
		if (found == code.end()) return refuse("back_code_missing");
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
	options.generic_graphics            = true;
	options.runtime_sampler_descriptors = runtime_samplers;
	options.shader_hash                 = module.ProgramHash();
	options.user_data                   = user_data;
	options.back_code                   = back;
	options.dump_ir                     = false;
	bool emitting                       = false;
	try {
		auto source = Recompiler::PrepareShaderSource(text->second, options);
		if (source.unsupported_call_pc != UINT32_MAX || !source.calls.empty()) return refuse("calls");
		auto        translated = Recompiler::TranslateProgram(source.decoded, options);
		const char* reason     = "shape";
		fit.plan               = IR::ExtractResourcePlan(translated.program);
		if (!IR::GenericGraphicsShape(fit.plan, fit.shape, &reason)) return refuse(reason);
		if (emit) {
			emitting         = true;
			const auto spirv = Recompiler::CompileProgram(std::move(translated), options, fit.shape, module.push_data_cursor).spirv;
			emitted.words    = spirv.size();
			emitted.ns       = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
			spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
			std::string          messages;
			tools.SetMessageConsumer([&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
				if (messages.empty()) messages = message;
			});
			spvtools::ValidatorOptions validator;
			validator.SetUniformBufferStandardLayout(true);
			validator.SetScalarBlockLayout(true);
			if (spirv.empty()) return refuse("emit: empty module");
			if (!tools.Validate(spirv.data(), spirv.size(), validator)) emitted.refusal = "spirv-val: " + messages;
		}
	} catch (const std::exception& error) {
		return refuse(emitting ? std::string("emit: ") + error.what() : std::string("translation_failed"));
	}
	return emitted;
}

std::string GenericRefusal(const ManifestModule& module, const Code& code) {
	return TranslateGeneric(module, code).refusal;
}

bool SamplerSister(const ManifestModule& module, const Code& code) {
	const auto plain = TranslateGeneric(module, code);
	return plain.refusal.empty() && IR::HasIndirectSamplers(plain.plan) && TranslateGeneric(module, code, true).refusal.empty();
}

using Image = IR::ResourceSpecialization::Image;

std::string ImageFieldDiff(const Image& a, const Image& b) {
	if (a.numeric_class != b.numeric_class) return "class";
	if (a.dimension != b.dimension) return "dimension";
	if (a.cube != b.cube) return "cube";
	if (a.mip_count != b.mip_count) return "mips";
	if (a.conversion_format != b.conversion_format) return "conversion";
	if (a.shader_swizzle != b.shader_swizzle) return "swizzle";
	if (a.srgb_decode != b.srgb_decode) return "srgb";
	if (a.skip_degamma != b.skip_degamma) return "degamma";
	if (a.fmask != b.fmask) return "fmask";
	if (a.table_capacity != b.table_capacity || a.table != b.table) return "table";
	return {};
}

Image Bare(Image view) {
	view.indirect_root              = Recompiler::IR::ImageResource::NoIndirectImage;
	view.indirect_mapping_offset    = 0;
	view.indirect_search_iterations = 0;
	view.heap                       = false;
	return view;
}

uint32_t HeapKindOf(const Image& view) {
	return 1u + static_cast<uint32_t>(view.numeric_class) * 2u + (view.cube ? 1u : 0u);
}

std::string RecipeUnbound(const IR::ResourcePlan& plan, const IR::ResourceSpecialization& shape,
                          const IR::ResourceSpecialization& exact) {
	const auto roots = plan.info.images.size();
	if (exact.images.size() < roots || shape.images.size() < roots) return "image-roots";
	const auto children = [&](const IR::ResourceSpecialization& from, uint32_t root) {
		std::vector<Image> out;
		for (size_t i = roots; i < from.images.size(); ++i) {
			if (from.images[i].indirect_root == root) out.push_back(from.images[i]);
		}
		return out;
	};
	for (uint32_t root = 0; root < roots; ++root) {
		const auto& image = plan.info.images[root];
		const auto& form  = shape.images[root];
		const auto& view  = exact.images[root];
		const auto  kids  = children(exact, root);
		const auto  forms = children(shape, root);
		std::vector<Image> views {view};
		views.insert(views.end(), kids.begin(), kids.end());
		if (form.indirect_mapping_offset == IR::RuntimeImageBank && image.atomic) {
			const bool narrow = view.conversion_format == Prospero::BufferFormat::k8UInt;
			if (narrow && std::ranges::none_of(forms, [](const Image& arm) {
				    return arm.conversion_format == Prospero::BufferFormat::k8UInt;
			    }))
				return "atomic-narrow";
			if (!narrow && view.conversion_format != Prospero::BufferFormat::kInvalid) return "atomic-conversion";
			if (view.cube || view.dimension != form.dimension) return "atomic-dimension";
			if (view.shader_swizzle != IR::ShaderImageIdentitySwizzle) return "atomic-swizzle";
			continue;
		}
		if (form.indirect_mapping_offset == IR::RuntimeImageBank || form.heap) {
			std::vector<uint32_t> kinds;
			if (form.indirect_mapping_offset == IR::RuntimeImageBank) kinds.push_back(HeapKindOf(form));
			for (const auto& arm: forms) kinds.push_back(HeapKindOf(arm));
			for (const auto& one: views) {
				if (one.fmask) return form.heap ? "heap-fmask" : "bank-fmask";
				if (one.conversion_format != Prospero::BufferFormat::kInvalid)
					return form.heap ? "heap-conversion" : "bank-conversion";
				if (std::ranges::find(kinds, HeapKindOf(one)) == kinds.end()) return form.heap ? "heap-kind" : "bank-kind";
			}
			continue;
		}
		if (form.indirect_search_iterations != 0u) {
			if (view.indirect_search_iterations > form.indirect_search_iterations) return "selector-keys";
			if (kids.size() > forms.size()) return "selector-views";
			for (const auto& one: views) {
				const auto diff = ImageFieldDiff(Bare(one), Bare(form));
				if (!diff.empty()) return "selector-" + diff;
			}
			continue;
		}
		if (!kids.empty() || view.indirect_search_iterations != 0u) return "plain-indirect";
		auto expected = Bare(form);
		if (std::ranges::any_of(forms, [&](const Image& arm) { return arm.numeric_class == view.numeric_class; }))
			expected.numeric_class = view.numeric_class;
		const auto diff = ImageFieldDiff(Bare(view), expected);
		if (!diff.empty()) return "plain-" + diff;
	}
	const auto sampler_roots = plan.info.samplers.size();
	if (exact.samplers.size() < sampler_roots || shape.samplers.size() < sampler_roots) return "sampler-roots";
	for (uint32_t root = 0; root < sampler_roots; ++root) {
		const auto& form = shape.samplers[root];
		const auto& view = exact.samplers[root];
		const auto  count = [&](const IR::ResourceSpecialization& from) {
			return std::ranges::count_if(from.samplers.begin() + static_cast<std::ptrdiff_t>(sampler_roots),
			                             from.samplers.end(), [&](const auto& one) { return one.indirect_root == root; });
		};
		if (form.indirect_search_iterations == 0u) {
			if (view.indirect_search_iterations != 0u || count(exact) != 0) return "sampler-indirect";
			continue;
		}
		if (view.indirect_search_iterations > form.indirect_search_iterations) return "sampler-keys";
		if (count(exact) > count(shape)) return "sampler-views";
	}
	return {};
}

std::string ImagesText(const IR::ResourceSpecialization& specialization) {
	std::string text;
	for (const auto& image: specialization.images) {
		text += fmt::format("{}{}{}", text.empty() ? "" : ",", "FUSX"[std::min(static_cast<uint32_t>(image.numeric_class), 3u)],
		                    static_cast<uint32_t>(image.dimension));
		if (image.cube) text += "c";
		if (image.mip_count != 1u) text += fmt::format("m{}", image.mip_count);
		if (image.conversion_format != Prospero::BufferFormat::kInvalid)
			text += fmt::format("f{}", static_cast<uint32_t>(image.conversion_format));
		if (image.indirect_root != IR::ImageResource::NoIndirectImage) text += fmt::format("r{}", image.indirect_root);
		if (image.indirect_mapping_offset == IR::RuntimeImageBank) text += "B";
		if (image.indirect_search_iterations != 0u) text += fmt::format("s{}", image.indirect_search_iterations);
		if (image.heap) text += "H";
	}
	return text;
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

uint32_t AddModule(Source& source, ManifestModule module) {
	const auto identity = Identity(module);
	if (!source.identities.insert(identity).second) {
		const auto found = std::ranges::find(source.identity, identity);
		return static_cast<uint32_t>(found - source.identity.begin());
	}
	const auto index = static_cast<uint32_t>(source.all.modules.size());
	source.by_program[{module.stage, module.ProgramHash()}].push_back(index);
	source.identity.push_back(identity);
	source.generic_of.push_back(ManifestNoStage);
	source.all.modules.push_back(std::move(module));
	return index;
}

uint32_t AddSamplerSisters(Source& source, const Code& code, uint32_t threads) {
	std::vector<uint32_t> forms;
	for (uint32_t i = 0; i < source.all.modules.size(); ++i) {
		const auto& module = source.all.modules[i];
		if (module.generic_graphics && !module.runtime_samplers && !module.runtime_buffers && module.stage == ShaderType::Pixel)
			forms.push_back(i);
	}
	std::vector<uint8_t>     sister(forms.size(), 0u);
	std::atomic<size_t>      next {0};
	std::vector<std::thread> workers;
	for (uint32_t t = 0; t < std::max(threads, 1u); ++t) {
		workers.emplace_back([&] {
			for (size_t n = next++; n < forms.size(); n = next++)
				sister[n] = SamplerSister(source.all.modules[forms[n]], code) ? 1u : 0u;
		});
	}
	for (auto& worker: workers) worker.join();
	uint32_t added = 0;
	for (size_t n = 0; n < forms.size(); ++n) {
		if (sister[n] == 0u) continue;
		auto module             = source.all.modules[forms[n]];
		module.runtime_samplers = true;
		const auto before       = source.all.modules.size();
		AddModule(source, std::move(module));
		added += source.all.modules.size() != before ? 1u : 0u;
	}
	return added;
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

std::string SamplersText(const IR::ResourcePlan& plan) {
	std::string text;
	for (const auto& sampler: plan.info.samplers) {
		text += text.empty() ? "" : ",";
		if (sampler.runtime_descriptor) {
			text += "rt";
			continue;
		}
		const auto& source = plan.descriptor_sources[sampler.source];
		if (!source.indirect_descriptor) {
			text += "d";
			continue;
		}
		const auto& indirect = *source.indirect_descriptor;
		text += indirect.table_array ? "tab" : indirect.selector ? "sel" : indirect.pointer_table ? "ptr" : "ind";
		if (!indirect.sources.empty()) text += fmt::format("{}", indirect.sources.size());
		if (indirect.table_scalar) text += "s";
	}
	return text;
}

static int RecipeFit(const Source& recorded, const Code& code, uint32_t threads, size_t list) {
	std::vector<uint32_t> exact;
	std::vector<uint32_t> generic;
	for (uint32_t i = 0; i < recorded.all.modules.size(); ++i) {
		const auto& module = recorded.all.modules[i];
		if (module.generic_graphics || !Graphics(module.stage)) continue;
		exact.push_back(i);
		generic.push_back(recorded.generic_of[i] == ManifestNoStage ? i : recorded.generic_of[i]);
	}
	std::ranges::sort(generic);
	generic.erase(std::unique(generic.begin(), generic.end()), generic.end());
	std::vector<GenericFit>  fits(generic.size());
	std::atomic<size_t>      next {0};
	std::vector<std::thread> workers;
	for (uint32_t t = 0; t < std::max(threads, 1u); ++t) {
		workers.emplace_back([&] {
			for (size_t n = next++; n < generic.size(); n = next++) fits[n] = TranslateGeneric(recorded.all.modules[generic[n]], code);
		});
	}
	for (auto& worker: workers) worker.join();
	std::map<std::string, std::set<uint64_t>> programs;
	std::map<std::string, uint32_t>           modules;
	std::vector<std::string>                  listed;
	for (const auto index: exact) {
		const auto& module = recorded.all.modules[index];
		const bool  prepared = recorded.generic_of[index] != ManifestNoStage;
		const auto  found    = std::ranges::lower_bound(generic, prepared ? recorded.generic_of[index] : index) - generic.begin();
		const auto& fit      = fits[static_cast<size_t>(found)];
		std::string verdict  = !fit.refusal.empty() ? "generic-refused:" + fit.refusal
		                                            : RecipeUnbound(fit.plan, fit.shape, module.specialization);
		if (!prepared) verdict = "no-gg " + verdict;
		if (verdict.empty()) verdict = "fits";
		if (module.runtime_samplers) verdict = "rs " + verdict;
		if (module.runtime_buffers) verdict = "rb " + verdict;
		programs[verdict].insert(module.ProgramHash());
		++modules[verdict];
		if (listed.size() < list && module.runtime_samplers) {
			const auto rs = TranslateGeneric(module, code, true);
			listed.push_back(fmt::format("  {:016x} samplers {} (rs translation: {} samplers {} shape {})",
			                             static_cast<unsigned long long>(module.ProgramHash()), SamplersText(fit.plan),
			                             rs.refusal.empty() ? "accepted" : rs.refusal, SamplersText(rs.plan),
			                             rs.shape.samplers.size()));
		}
		if (listed.size() < list)
			listed.push_back(fmt::format("  {:016x} {}: {}\n    exact   {}\n    generic {}",
			                             static_cast<unsigned long long>(module.ProgramHash()), module.stage == ShaderType::Pixel ? "ps" : module.stage == ShaderType::Mesh ? "ms" : "vs", verdict,
			                             ImagesText(module.specialization), ImagesText(fit.shape)));
	}
	std::printf("recipe fit of %zu exact graphics modules (%zu generic forms translated)\n", exact.size(),
	            generic.size());
	for (const auto& [verdict, count]: modules)
		std::printf("  %-40s modules %4u programs %4zu\n", verdict.c_str(), count, programs[verdict].size());
	for (const auto& line: listed) std::printf("%s\n", line.c_str());
	return 0;
}

static int RuntimeSamplerCensus(const Source& recorded, const Code& code, uint32_t threads, size_t list) {
	std::map<uint64_t, uint32_t> programs;
	for (uint32_t i = 0; i < recorded.all.modules.size(); ++i) {
		const auto& module = recorded.all.modules[i];
		if (module.generic_graphics && module.stage == ShaderType::Pixel) programs.try_emplace(module.ProgramHash(), i);
	}
	std::vector<std::pair<uint64_t, uint32_t>> work(programs.begin(), programs.end());
	std::vector<std::string>                   verdicts(work.size());
	std::vector<uint64_t>                      emitted_ns(work.size(), 0u);
	std::vector<size_t>                        emitted_words(work.size(), 0u);
	std::vector<size_t>                        plain_words(work.size(), 0u);
	const auto                                 started = std::chrono::steady_clock::now();
	std::atomic<size_t>                        next {0};
	std::vector<std::thread>                   workers;
	for (uint32_t t = 0; t < std::max(threads, 1u); ++t) {
		workers.emplace_back([&] {
			for (size_t n = next++; n < work.size(); n = next++) {
				const auto& module = recorded.all.modules[work[n].second];
				const auto  normal = TranslateGeneric(module, code);
				if (!normal.refusal.empty()) {
					verdicts[n] = "gg refused";
					continue;
				}
				if (!IR::HasIndirectSamplers(normal.plan)) {
					verdicts[n] = "no indirect sampler";
					continue;
				}
				GenericFit rs;
				const auto emitted = EmitGeneric(module, code, true, true, &rs);
				const bool runtime =
				    std::ranges::any_of(rs.plan.info.samplers, [](const IR::SamplerResource& s) { return s.runtime_descriptor; });
				verdicts[n] = !rs.refusal.empty()        ? "indirect, rs refused: " + rs.refusal
				              : !runtime                 ? "indirect, rs has no run-time sampler"
				              : !emitted.refusal.empty() ? "indirect, rs accepted, " + emitted.refusal
				                                         : "indirect, rs form accepted, emitted and valid";
				if (emitted.words != 0u) {
					emitted_ns[n]    = emitted.ns;
					emitted_words[n] = emitted.words;
					plain_words[n]   = EmitGeneric(module, code, false, true).words;
				}
			}
		});
	}
	for (auto& worker: workers) worker.join();
	const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
	std::map<std::string, uint32_t> counts;
	for (const auto& verdict: verdicts) ++counts[verdict];
	std::printf("run-time sampler census of %zu generic pixel programs\n", work.size());
	for (const auto& [verdict, count]: counts) std::printf("  %-40s %5u\n", verdict.c_str(), count);
	const auto emitted = std::ranges::count_if(emitted_words, [](size_t words) { return words != 0u; });
	uint64_t   total_ns = 0;
	size_t     total_words = 0;
	size_t     total_plain = 0;
	size_t     largest     = 0;
	for (size_t n = 0; n < work.size(); ++n) {
		total_ns += emitted_ns[n];
		total_words += emitted_words[n];
		total_plain += plain_words[n];
		largest = std::max(largest, emitted_words[n]);
	}
	std::printf("gg+rs modules emitted %td, translation and emission %.1f s of CPU (%.1f ms each), %zu SPIR-V words, "
	            "census wall %.1f s on %u threads\n",
	            emitted, static_cast<double>(total_ns) / 1e9,
	            emitted != 0 ? static_cast<double>(total_ns) / 1e6 / static_cast<double>(emitted) : 0.0, total_words, wall,
	            std::max(threads, 1u));
	std::printf("gg+rs words %zu against %zu for the plain gg modules of the same programs, largest gg+rs module %zu words\n",
	            total_words, total_plain, largest);
	size_t listed = 0;
	for (size_t n = 0; n < work.size() && listed < list; ++n) {
		if (verdicts[n].rfind("indirect", 0) != 0) continue;
		++listed;
		std::printf("  %016llx %s\n", static_cast<unsigned long long>(work[n].first), verdicts[n].c_str());
	}
	return 0;
}

int RunEffectsCoverage(int argc, char** argv) {
	if (argc < 4) {
		std::fprintf(stderr, "usage: kyty_graphics_bench --effects-coverage CODE RECORDED.kpm [--source NAME=FILE.kpm]... "
		                     "[--threads N] [--no-translate] [--static-depth-clip] [--list N] [--recipe-fit] [--rs-census]\n");
		return 2;
	}
	std::vector<std::pair<std::string, std::string>> sources;
	uint32_t                                         threads   = 6;
	bool                                             translate = true;
	bool                                             dynamic_clip = true;
	size_t                                           list      = 0;
	bool                                             fit       = false;
	bool                                             census    = false;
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
		} else if (arg == "--recipe-fit") {
			fit = true;
		} else if (arg == "--rs-census") {
			census = true;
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
	if (fit) return RecipeFit(recorded, code, threads, list);
	if (census) return RuntimeSamplerCensus(recorded, code, threads, list);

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
	for (uint32_t i = 0, exact_count = static_cast<uint32_t>(served.size()); i < exact_count; ++i) {
		const auto& module = recorded.all.modules[i];
		if (!module.runtime_samplers || module.runtime_buffers || module.stage != ShaderType::Pixel || !ManifestHasGenericForm(module) ||
		    recorded.generic_of[i] == ManifestNoStage)
			continue;
		auto sister             = ManifestGenericForm(module);
		sister.runtime_samplers = true;
		const auto index        = AddModule(recorded, std::move(sister));
		if (index == accepted.size()) {
			const auto& form = recorded.all.modules[recorded.generic_of[i]];
			refusal.push_back(!translate || SamplerSister(form, code) ? std::string() : std::string("no sampler sister"));
			accepted.push_back(refusal.back().empty() ? 1 : 0);
			served.push_back(ManifestNoStage);
		}
		served[i] = index;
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
		if (!same && translate)
			std::printf("source %s: %u generic sampler sister forms prepared from the code\n", sources[i].first.c_str(),
			            AddSamplerSisters(columns[i], code, threads));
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
