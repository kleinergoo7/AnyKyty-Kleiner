#include "common/emulatorConfig.h"
#include "common/fallback.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/renderer/pipeline/manifestStartup.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineShaderOptions.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineStoreFormat.h"
#include "kytyShaderStoreStamp.h"

#include <algorithm>
#include <bit>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <thread>
#include <tuple>

using namespace Libs::Graphics;
namespace Recompiler = ShaderRecompiler;
namespace IR = Recompiler::IR;
namespace Store = ShaderStoreFormat;

bool DryRunSpecialization(const ManifestModule& recipe, const IR::Program& program, const IR::ResourcePlan& plan,
                          bool runtime_stride, IR::ResourceSpecialization& specialization, std::string& refusal) {
	specialization = recipe.specialization;
	if (!ResolveManifestSpecialization(recipe, program, plan, specialization, refusal)) return false;
	if (runtime_stride) IR::ReadStridesAtRunTime(plan, specialization);
	if (recipe.stage == ShaderType::Compute) IR::ShareNullBufferVariants(plan, specialization, runtime_stride);
	return true;
}

namespace {

struct HostProfile {
	uint64_t stamp = 0;
	Recompiler::Spirv::Profile spirv {};
	uint32_t max_shared_memory = 0;
	uint32_t subgroup = 0;
	uint32_t compute_subgroup = 0;

	bool Read(std::istream& file) {
		IR::Writer layout;
		Store::IoStoreHeader(layout, stamp, spirv, max_shared_memory, subgroup, compute_subgroup);
		if (!file.read(reinterpret_cast<char*>(layout.bytes.data()), layout.bytes.size())) return false;
		IR::Reader reader {layout.bytes};
		Store::IoStoreHeader(reader, stamp, spirv, max_shared_memory, subgroup, compute_subgroup);
		return reader.ok && stamp != 0 && subgroup != 0 && compute_subgroup != 0;
	}

	void Apply(ManifestModule& recipe) const {
		if (auto* compute = std::get_if<ShaderComputeInputInfo>(&recipe.input)) {
			compute->host_subgroup_size = compute_subgroup;
			compute->lds_storage = uint64_t {compute->lds_size_dwords} * 4u > max_shared_memory;
		} else if (auto* vertex = std::get_if<ShaderVertexInputInfo>(&recipe.input)) {
			if (recipe.stage == ShaderType::Mesh) vertex->mesh.host_subgroup_size = subgroup;
			if (vertex->clip_space.enabled) std::ranges::fill(vertex->clip_space.half_extent, 8192.0f);
		}
	}
};

struct CodeDigest {
	uint64_t hash = 0;
	uint32_t words = 0;

	explicit operator bool() const { return words != 0; }
	auto operator<=>(const CodeDigest&) const = default;
};

CodeDigest Digest(std::span<const uint32_t> spirv) {
	if (spirv.empty()) return {};
	return {XXH3_64bits(spirv.data(), spirv.size_bytes()), static_cast<uint32_t>(spirv.size())};
}

using StoredModules = std::set<std::tuple<ShaderType, uint64_t, CodeDigest>>;
using CodeStore = std::unordered_map<uint64_t, std::vector<uint32_t>>;

bool ReadReference(std::istream& file, StoredModules& modules) {
	std::vector<uint8_t> packed;
	std::vector<uint8_t> raw;
	for (;;) {
		Store::Frame frame;
		if (!file.read(reinterpret_cast<char*>(&frame), sizeof(frame))) return file.eof() && file.gcount() == 0;
		constexpr size_t max_record = 256u << 20;
		if (frame.compressed_size > max_record || frame.raw_size > max_record) return false;
		packed.resize(frame.compressed_size);
		if (!file.read(reinterpret_cast<char*>(packed.data()), packed.size()) ||
		    !Store::DecodeShaderStoreFrame(frame, packed, raw)) return false;
		IR::Reader reader {raw, {}, true, max_record};
		Store::Record type;
		IR::IoAll(reader, type);
		if (!reader.ok) return false;
		if (type == Store::Record::GraphicsPipeline || type == Store::Record::NativeGraphicsPipeline ||
		    type == Store::Record::TessellationLayout) continue;
		ShaderProgramKey key;
		ShaderModule module;
		std::vector<uint32_t> spirv, plain;
		if (type == Store::Record::Module) {
			std::vector<uint8_t> plan;
			Store::IoStoreModule(reader, key, module, plan, spirv, plain);
		} else if (type == Store::Record::TableModule) {
			uint32_t cursor = 0;
			if (!Store::DecodeTableModuleRecord(reader, key, cursor, module, spirv, plain)) return false;
		} else {
			return false;
		}
		if (!reader.ok || !reader.bytes.empty() || spirv.empty()) return false;
		modules.emplace(key.stage, key.hash, Digest(spirv));
		if (!plain.empty()) modules.emplace(key.stage, key.hash, Digest(plain));
	}
}

struct HistoryKey {
	bool compute = false;
	std::array<uint64_t, 4> shaders {};
	uint32_t words = 0;

	auto operator<=>(const HistoryKey&) const = default;
};

uint32_t SizeBucket(uint32_t words) {
	if (words < 50'000) return std::bit_width(words);
	return 16 + words / 50'000;
}

struct CompileHistory {
	std::map<uint64_t, std::vector<double>> modules;
	std::map<HistoryKey, std::vector<double>> variants;
	std::map<std::pair<bool, uint32_t>, std::vector<double>> sizes;

	bool Read(const char* path) {
		std::ifstream file(path);
		if (!file) return false;
		for (std::string line; std::getline(file, line);) {
			const std::string_view marker = "[kyty-pipeline-compile] ";
			const auto at = line.find(marker);
			if (at == std::string::npos) continue;
			HistoryKey key;
			const auto get = [&](std::string_view name) -> std::string_view {
				const auto fields = std::string_view(line).substr(at + marker.size() - 1);
				const auto start = fields.find(name);
				if (start == std::string_view::npos) return {};
				const auto value = fields.substr(start + name.size());
				return value.substr(0, value.find(' '));
			};
			const auto kind = get(" kind=");
			if (get(" result=") != "Success" || (kind != "compute" && kind != "graphics")) continue;
			key.compute = kind == "compute";
			const auto binary = get(" binary=");
			const auto cache = get(" cache=");
			if (binary == "present" || cache == "hit" || cache == "lookup") continue;
			uint64_t words = 0;
			if (!ManifestText::ParseNumber(get(" words="), words) || words > UINT32_MAX) continue;
			key.words = static_cast<uint32_t>(words);
			if (key.compute) {
				if (!ManifestText::ParseNumber(get(" cs="), key.shaders[0], 16)) continue;
			} else {
				if (!ManifestText::ParseNumber(get(" vs="), key.shaders[0], 16))
					ManifestText::ParseNumber(get(" ms="), key.shaders[0], 16);
				ManifestText::ParseNumber(get(" hs="), key.shaders[1], 16);
				ManifestText::ParseNumber(get(" ds="), key.shaders[2], 16);
				ManifestText::ParseNumber(get(" ps="), key.shaders[3], 16);
			}
			const auto duration = line.rfind(" ms=");
			if (duration == std::string::npos) continue;
			const auto value = std::string_view(line).substr(duration + 4);
			double elapsed = 0;
			const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), elapsed);
			if (error != std::errc() || end == value.data() + value.size() || *end != ' ' ||
			    !std::isfinite(elapsed) || elapsed < 0) continue;
			uint64_t module = 0;
			if (key.compute && ManifestText::ParseNumber(get(" module="), module, 16) && module != 0)
				modules[module].push_back(elapsed);
			variants[key].push_back(elapsed);
			sizes[{key.compute, SizeBucket(key.words)}].push_back(elapsed);
		}
		return !file.bad();
	}

	void Sort() {
		for (auto& [key, samples]: modules) std::ranges::sort(samples);
		for (auto& [key, samples]: variants) std::ranges::sort(samples);
		for (auto& [key, samples]: sizes) std::ranges::sort(samples);
	}

	std::optional<double> Predict(HistoryKey key, uint64_t module) const {
		const auto median = [](const auto& samples) {
			return (samples[(samples.size() - 1) / 2] + samples[samples.size() / 2]) / 2.0;
		};
		if (const auto it = modules.find(module); it != modules.end()) return median(it->second);
		const auto nearest = [](const auto& samples, auto at, uint32_t target, auto size, auto compatible) {
			const auto distance = [&](auto it) -> uint32_t {
				if (it == samples.end() || !compatible(it->first)) return UINT32_MAX;
				const uint32_t words = size(it->first);
				return words > target ? words - target : target - words;
			};
			if (at != samples.begin() && distance(std::prev(at)) < distance(at)) --at;
			return distance(at) == UINT32_MAX ? samples.end() : at;
		};
		const auto match = nearest(variants, variants.lower_bound(key), key.words,
		                           [](const auto& entry) { return entry.words; },
		                           [&](const auto& entry) {
		                               return entry.compute == key.compute && entry.shaders == key.shaders;
		                           });
		if (match != variants.end() && SizeBucket(match->first.words) == SizeBucket(key.words))
			return median(match->second);
		const auto bucket = SizeBucket(key.words);
		const auto size = nearest(sizes, sizes.lower_bound({key.compute, bucket}), bucket,
		                          [](const auto& entry) { return entry.second; },
		                          [&](const auto& entry) { return entry.first == key.compute; });
		if (size != sizes.end()) return median(size->second);
		return {};
	}
};

struct Options {
	uint32_t threads = 8;
	uint32_t table_limit = 262144;
	uint32_t sampler_limit = UINT32_MAX;
	uint32_t rt_oracle = 1;
	bool native_rt = true;
	bool rt_emulation = false;
	bool cold = false;
	std::string spirv_dir;
};

struct Output {
	CodeDigest code;
	CodeDigest plain;
	CodeDigest guest;
	uint64_t variant = 0;
	uint64_t guest_variant = 0;
	std::string refusal;
};

struct Translator {
	const CodeStore& code;
	const HostProfile& host;
	const Options& settings;
	std::unordered_set<uint64_t> runtime_strides;

	void Observe(const ManifestModule& recipe) {
		if (recipe.stage == ShaderType::Compute &&
		    std::ranges::any_of(recipe.specialization.buffers, [](const auto& buffer) {
			    return IR::HasRuntimeStride(buffer.packed_stride);
		    }))
			runtime_strides.insert(recipe.ProgramHash());
	}

	bool Translate(const ManifestModule& recipe, std::span<const uint32_t> text, std::span<const uint32_t> back,
	               bool guest, CodeDigest& spirv, CodeDigest& plain, uint64_t& id, std::string& refusal) const {
		Recompiler::CompileOptions options;
		std::visit([&](const auto& input) { options = StageCompileOptions(input, host.subgroup); }, recipe.input);
		const std::vector<uint32_t> user_data(recipe.user_data_count);
		const bool native = host.spirv.ray_query && settings.native_rt && !guest;
		SetShaderCompileOptions(options, recipe.ProgramHash(), user_data, back, native,
		                        {.generic_graphics = recipe.generic_graphics, .runtime_buffers = recipe.runtime_buffers,
		                         .runtime_samplers = recipe.runtime_samplers});
		options.profile = &host.spirv;
		options.sampler_limit = settings.sampler_limit;
		options.plain_mip_stats_variant = recipe.stage == ShaderType::Pixel;

		auto source = PrepareManifestShader(recipe, text, options, refusal);
		if (!source) return false;
		auto translated = Recompiler::TranslateProgram(source->linked ? source->linked->decoded : source->decoded, options);
		const auto plan = IR::ExtractResourcePlan(translated.program);
		const bool runtime_stride = recipe.stage == ShaderType::Vertex || recipe.stage == ShaderType::Mesh ||
		                            recipe.stage == ShaderType::Pixel ||
		                            (recipe.stage == ShaderType::Compute && runtime_strides.contains(recipe.ProgramHash()));
		IR::ResourceSpecialization specialization;
		if (!DryRunSpecialization(recipe, translated.program, plan, runtime_stride, specialization, refusal)) {
			if (recipe.generic_graphics) refusal.insert(0, "generic_");
			return false;
		}
		const auto bvh = translated.bvh;
		auto result = Recompiler::CompileProgram(std::move(translated), options, specialization, recipe.push_data_cursor);
		if (result.spirv.empty()) {
			refusal = result.required_samplers > settings.sampler_limit ? "sampler_limit" : "empty_spirv";
			return false;
		}
		spirv = Digest(result.spirv);
		plain = Digest(result.spirv_plain);
		if (!settings.spirv_dir.empty() && !guest) {
			char name[64];
			std::snprintf(name, sizeof(name), "/%d.%016llx.%016llx.spv", static_cast<int>(recipe.stage),
			              static_cast<unsigned long long>(recipe.ProgramHash()), static_cast<unsigned long long>(spirv.hash));
			std::ofstream out(settings.spirv_dir + name, std::ios::binary);
			out.write(reinterpret_cast<const char*>(result.spirv.data()), static_cast<std::streamsize>(result.spirv.size() * 4u));
		}
		const auto key = ManifestShaderProgramKey(recipe, guest, std::get_if<ShaderComputeInputInfo>(&recipe.input));
		const auto info = std::move(result.program).TakeCompiledInfo();
		IR::Writer identity;
		IR::IoAll(identity, key.stage, key.hash, key.user_data_count, key.static_state,
		          info.bindings.push_data_start_dword, specialization);
		if (!recipe.function_code.empty()) identity.Raw(recipe.function_code.data(), recipe.function_code.size() * sizeof(uint32_t));
		if (bvh != ShaderBvh::None) IR::IoAll(identity, info, spirv.hash, plain.hash);
		id = XXH3_64bits(identity.bytes.data(), identity.bytes.size());
		return info.info.ray_query;
	}

	Output Run(const ManifestModule& recipe) const {
		const auto text = code.find(recipe.code_hash);
		const auto back = code.find(recipe.back_hash);
		if (text == code.end() || (recipe.back_hash != 0 && back == code.end())) return {.refusal = "missing_code"};
		const std::span<const uint32_t> back_code = back == code.end() ? std::span<const uint32_t> {} : back->second;
		Output out;
		const auto ran = Common::Fallback::Run("dry-run shader translation failed", "ShaderDryRun",
		                                               recipe.ProgramHash(), 0, true, [&] {
			const bool query = Translate(recipe, text->second, back_code, false, out.code, out.plain, out.variant, out.refusal);
			if (host.spirv.ray_query && settings.native_rt && recipe.stage == ShaderType::Compute && (!out.code || query)) {
				CodeDigest plain;
				std::string refusal;
				Translate(recipe, text->second, back_code, true, out.guest, plain, out.guest_variant, refusal);
				if (!out.guest && out.refusal.empty()) out.refusal = std::move(refusal);
			}
		});
		if (!ran) out.refusal = "translation_failed";
		return out;
	}
};

struct Prediction {
	uint32_t compiles = 0;
	uint32_t unpriced = 0;
	double driver_ms = 0;

	void Add(const CompileHistory& history, const HistoryKey& key, uint64_t module = 0) {
		++compiles;
		if (const auto ms = history.Predict(key, module)) driver_ms += *ms;
		else ++unpriced;
	}

	void Print(const char* kind) const {
		std::printf("%s predicted_compiles=%u predicted_driver_ms=%.1f unpriced=%u\n", kind, compiles, driver_ms, unpriced);
	}
};

}

int RunShaderDryRun(int argc, char** argv, std::span<const uint8_t> manifest_bytes, const CodeStore& code) {
	Options settings;
	CompileHistory history;
	for (int i = 5; i < argc; ++i) {
		const std::string_view arg = argv[i];
		if (arg == "--cold") {
			settings.cold = true;
			continue;
		}
		if (arg == "--rt-emulation") {
			settings.rt_emulation = true;
			continue;
		}
		if (arg == "--no-native-rt") {
			settings.native_rt = false;
			continue;
		}
		if (i + 1 == argc) return 2;
		if (arg == "--spirv") {
			settings.spirv_dir = argv[++i];
			continue;
		}
		if (arg == "--history") {
			if (history.Read(argv[++i])) continue;
			std::fprintf(stderr, "dry-run: cannot read compile log %s\n", argv[i]);
			return 2;
		}
		uint64_t value = 0;
		if (!ManifestText::ParseNumber(argv[++i], value) || value > UINT32_MAX) return 2;
		if (arg == "--threads" && value >= 1 && value <= 64) settings.threads = value;
		else if (arg == "--table-limit") settings.table_limit = value;
		else if (arg == "--sampler-limit") settings.sampler_limit = value;
		else if (arg == "--rt-oracle") settings.rt_oracle = value;
		else return 2;
	}
	history.Sort();

	HostProfile host;
	StoredModules reference;
	std::ifstream store(argv[4], std::ios::binary);
	if (!host.Read(store) || (!settings.cold && !ReadReference(store, reference))) {
		std::fprintf(stderr, "dry-run: cannot decode reference shader store %s\n", argv[4]);
		return 3;
	}
	PipelineManifest recorded;
	uint32_t skipped = 0;
	if (code.empty() || !LoadManifest(manifest_bytes, recorded, &skipped) || recorded.modules.empty()) {
		std::fprintf(stderr, "dry-run: cannot read the manifest or code store\n");
		return 3;
	}
	Config::Initialize();
	Config::ConfigOptions config {.native_rt = host.spirv.ray_query && settings.native_rt, .rt_emulation = settings.rt_emulation,
	                              .rt_oracle = settings.rt_oracle};
	Config::Load(config);
	Log::Initialize();
	IR::SetComputeIndirectFloors(256, 8);
	IR::SetRuntimeImageTableLimit(settings.table_limit);
	Translator translator {code, host, settings};
	for (auto& recipe: recorded.modules) {
		host.Apply(recipe);
		translator.Observe(recipe);
	}
	const auto recorded_modules = recorded.modules.size();
	PipelineManifest manifest;
	std::vector<uint32_t> generic_of;
	{
		std::unordered_map<uint64_t, uint32_t> module_index, pipeline_index;
		std::unordered_set<uint32_t> mixed_float_modes;
		std::vector<uint32_t> exact, generic;
		MergeLoadedManifest(manifest, module_index, pipeline_index, mixed_float_modes, recorded, true, {}, &exact,
		                    &generic);
		generic_of.assign(manifest.modules.size(), ManifestNoStage);
		for (size_t i = 0; i < exact.size(); ++i)
			if (generic[i] != exact[i] && ManifestServedByGenericForm(manifest.modules[exact[i]]))
				generic_of[exact[i]] = generic[i];
	}
	std::printf("dry-run: build=%016llx reference=%016llx manifest_modules=%zu stored_modules=%zu skipped_records=%u\n",
	            static_cast<unsigned long long>(KYTY_SHADER_STORE_STAMP), static_cast<unsigned long long>(host.stamp),
	            recorded_modules, reference.size(), skipped);
	std::fflush(stdout);
	std::vector<Output> results(manifest.modules.size());
	std::vector<uint8_t> translated(manifest.modules.size(), 0);
	const auto translate = [&](const std::vector<uint32_t>& indices) {
		std::atomic<size_t> next {0};
		std::vector<std::jthread> workers;
		for (uint32_t n = 0; n < settings.threads; ++n) {
			workers.emplace_back([&] {
				for (;;) {
					const auto at = next.fetch_add(1, std::memory_order_relaxed);
					if (at >= indices.size()) return;
					results[indices[at]] = translator.Run(manifest.modules[indices[at]]);
				}
			});
		}
		workers.clear();
		for (const auto index: indices) translated[index] = 1;
	};
	std::vector<uint32_t> first;
	for (uint32_t i = 0; i < manifest.modules.size(); ++i)
		if (generic_of[i] == ManifestNoStage) first.push_back(i);
	translate(first);
	std::unordered_set<uint64_t> pipeline_ids;
	for (const auto& pipeline: manifest.pipelines) pipeline_ids.insert(ManifestPipelineIdentity(pipeline));
	const auto accepted = [&](uint32_t generic) { return static_cast<bool>(results[generic].code); };
	std::vector<uint8_t> superseded(manifest.pipelines.size(), 0);
	std::vector<uint8_t> wanted(manifest.modules.size(), 0);
	for (size_t i = 0; i < manifest.pipelines.size(); ++i) {
		const auto& pipeline = manifest.pipelines[i];
		const auto prepared = [&](const std::array<uint32_t, 4>& stages) {
			auto upgraded = pipeline;
			upgraded.stages = stages;
			return pipeline_ids.contains(ManifestPipelineIdentity(upgraded));
		};
		superseded[i] = ExactStagesSuperseded(pipeline.stages, generic_of, accepted, prepared);
		if (superseded[i]) continue;
		for (const auto stage: pipeline.stages)
			if (stage != ManifestNoStage) wanted[stage] = 1;
	}
	std::vector<uint32_t> second;
	for (uint32_t i = 0; i < manifest.modules.size(); ++i)
		if (generic_of[i] != ManifestNoStage && (wanted[i] || !accepted(generic_of[i]))) second.push_back(i);
	translate(second);
	Config::Shutdown();
	const auto superseded_modules = static_cast<uint32_t>(std::ranges::count(translated, uint8_t {0}));
	const auto superseded_pipelines = static_cast<uint32_t>(std::ranges::count(superseded, uint8_t {1}));

	const auto changed = [&](const ManifestModule& recipe, CodeDigest digest) {
		return digest && !reference.contains({recipe.stage, recipe.ProgramHash(), digest});
	};
	Prediction compute;
	Prediction graphics;
	StoredModules compute_seen;
	std::unordered_set<GraphicsPipelineKey, PipelineCache::GraphicsPipelineKeyHash> graphics_seen;
	std::map<std::string, uint32_t> refusals;
	uint32_t unchanged = 0, changed_modules = 0, failed = 0, generic_refused = 0, partial = 0;
	for (size_t i = 0; i < results.size(); ++i) {
		if (!translated[i]) continue;
		const auto& recipe = manifest.modules[i];
		const auto& out = results[i];
		if (!out.refusal.empty()) ++refusals[out.refusal];
		if (!out.code && !out.guest) {
			++(out.refusal.starts_with("generic_") ? generic_refused : failed);
			continue;
		}
		partial += !out.refusal.empty();
		const bool differs = changed(recipe, out.code) || changed(recipe, out.plain) || changed(recipe, out.guest);
		++(differs ? changed_modules : unchanged);
		if (recipe.stage != ShaderType::Compute) continue;
		const auto count = [&](CodeDigest digest, uint64_t id) {
			if (changed(recipe, digest) && compute_seen.emplace(recipe.stage, recipe.ProgramHash(), digest).second)
				compute.Add(history, {true, {recipe.ProgramHash()}, digest.words}, id);
		};
		count(out.code, out.variant);
		count(out.guest, out.guest_variant);
	}
	uint32_t blocked_graphics = 0;
	for (size_t i = 0; i < manifest.pipelines.size(); ++i) {
		if (superseded[i]) continue;
		const auto& pipeline = manifest.pipelines[i];
		HistoryKey key;
		auto pipeline_key = pipeline.key;
		pipeline_key.stage_ids = {};
		bool differs = false, blocked = false;
		for (size_t slot = 0; slot < pipeline.stages.size(); ++slot) {
			const auto index = pipeline.stages[slot];
			if (index == ManifestPipeline::NoStage) continue;
			const auto& recipe = manifest.modules[index];
			const auto& out = results[index];
			const bool plain = slot == 3 && pipeline.plain_pixel;
			const auto digest = plain ? out.plain : out.code;
			pipeline_key.stage_ids[slot] = plain ? out.variant ^ PlainModuleIdXor : out.variant;
			differs |= changed(recipe, digest);
			blocked |= !digest;
			key.shaders[slot] = recipe.ProgramHash();
			key.words += digest.words;
		}
		blocked_graphics += blocked;
		if (!blocked && differs && graphics_seen.insert(pipeline_key).second) graphics.Add(history, key);
	}
	std::printf("changed_modules=%u unchanged_modules=%u generic_refused=%u failed_modules=%u "
	            "partial_modules=%u blocked_graphics=%u\n",
	            changed_modules, unchanged, generic_refused, failed, partial, blocked_graphics);
	std::printf("generic_forms=%zu exact_superseded_modules=%u exact_superseded_pipelines=%u\n",
	            manifest.modules.size() - recorded_modules, superseded_modules, superseded_pipelines);
	for (const auto& [reason, count]: refusals) std::printf("refused=%s count=%u\n", reason.c_str(), count);
	compute.Print("compute");
	graphics.Print("graphics");
	Prediction {compute.compiles + graphics.compiles, compute.unpriced + graphics.unpriced,
	            compute.driver_ms + graphics.driver_ms}.Print("total");
	return failed || skipped || partial ? 1 : 0;
}
