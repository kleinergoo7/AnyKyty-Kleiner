#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineLibrary.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineShaderOptions.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fmt/format.h>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <xxhash.h>
#include <zstd.h>

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

namespace {

using Fields = std::map<std::string, std::string>;

std::vector<uint8_t> ReadFile(const std::string& path) {
	std::ifstream in(path, std::ios::binary | std::ios::ate);
	const auto    size = in.tellg();
	if (size <= 0 || !in.seekg(0)) return {};
	std::vector<uint8_t> bytes(static_cast<size_t>(size));
	if (!in.read(reinterpret_cast<char*>(bytes.data()), size)) return {};
	return bytes;
}

void ReadCodeStore(const std::vector<uint8_t>& store, std::unordered_map<uint64_t, std::vector<uint32_t>>& code) {
	for (size_t at = 8; at + 16 <= store.size();) {
		uint64_t digest = 0;
		uint32_t words  = 0;
		uint32_t packed = 0;
		std::memcpy(&digest, store.data() + at, 8);
		std::memcpy(&words, store.data() + at + 8, 4);
		std::memcpy(&packed, store.data() + at + 12, 4);
		at += 16;
		if (at + packed > store.size()) break;
		if (ZSTD_getFrameContentSize(store.data() + at, packed) != words * 4ull) break;
		if (!code.contains(digest)) {
			std::vector<uint32_t> text(words);
			if (ZSTD_decompress(text.data(), words * 4ull, store.data() + at, packed) == words * 4ull)
				code.emplace(digest, std::move(text));
		}
		at += packed;
	}
}

std::string KeyText(const ManifestModule& module) {
	PipelineManifest one;
	one.modules.push_back(module);
	const auto       bytes = SaveManifest(one);
	std::string_view all(reinterpret_cast<const char*>(bytes.data()), bytes.size());
	auto             at = all.find("\nM ");
	if (at == std::string_view::npos) return {};
	at              = all.find(' ', at + 3);
	const auto stop = all.find('\n', at + 1);
	return std::string(all.substr(at + 1, stop == std::string_view::npos ? std::string_view::npos : stop - at - 1));
}

std::vector<std::string_view> SplitOn(std::string_view text, char separator) {
	std::vector<std::string_view> parts;
	size_t                        start = 0;
	while (start <= text.size()) {
		const auto stop = text.find(separator, start);
		parts.push_back(text.substr(start, stop == std::string_view::npos ? std::string_view::npos : stop - start));
		if (stop == std::string_view::npos) break;
		start = stop + 1;
	}
	return parts;
}

Fields FieldsOf(std::string_view text) {
	Fields     fields;
	const auto tokens = SplitOn(text, ' ');
	for (size_t t = 1; t < tokens.size(); ++t) {
		const auto token = tokens[t];
		if (token.empty()) continue;
		const auto eq    = token.find('=');
		const auto key   = std::string(token.substr(0, eq));
		const auto value = eq == std::string_view::npos ? std::string_view("1") : token.substr(eq + 1);
		if (key == "fn") {
			fields[key] = fmt::format("{:016x}", XXH3_64bits(value.data(), value.size()));
		} else if (key == "sb" || key == "si" || key == "ss") {
			const auto                                      elements = SplitOn(value, ',');
			std::map<std::string, std::vector<std::string>> columns;
			for (size_t e = 0; e < elements.size(); ++e) {
				if (elements[e] == "-") continue;
				for (const auto part: SplitOn(elements[e], '/')) {
					const auto colon = part.find(':');
					auto&      column = columns[key + "." + std::string(part.substr(0, colon))];
					column.resize(elements.size());
					column[e] = colon == std::string_view::npos ? "1" : std::string(part.substr(colon + 1));
				}
			}
			fields[key + "#"] = std::to_string(elements.size());
			for (auto& [name, column]: columns) {
				column.resize(elements.size());
				std::string joined;
				for (size_t e = 0; e < column.size(); ++e) joined += (e != 0 ? "," : "") + column[e];
				fields[name] = std::move(joined);
			}
		} else {
			fields[key] = std::string(value);
		}
	}
	return fields;
}

std::string Serialize(const Fields& fields, const std::string& without = {}) {
	std::string out;
	for (const auto& [name, value]: fields) {
		if (name == without) continue;
		out += name;
		out += '=';
		out += value;
		out += '\x1f';
	}
	return out;
}

std::string GroupOf(const std::string& name) {
	const auto at = name.find_first_of(".#");
	return at == std::string::npos ? name : name.substr(0, at) + ".*";
}

std::string SerializeWithoutGroup(const Fields& fields, const std::string& group) {
	std::string out;
	for (const auto& [name, value]: fields) {
		if (GroupOf(name) == group) continue;
		out += name;
		out += '=';
		out += value;
		out += '\x1f';
	}
	return out;
}

void Prefixed(Fields& into, const std::string& prefix, const Fields& from) {
	for (const auto& [name, value]: from) into[prefix + name] = value;
}

constexpr uint8_t Recorded = 1;
constexpr uint8_t Prepared = 2;

struct RawModule {
	ManifestModule module;
	uint8_t        sources = 0;
};

struct PipeRecord {
	std::array<uint64_t, 4> stages {};
	bool                    neg = false, clip = true, mhull = false, pvlast = false, sshade = false, a2c = false;
	uint32_t                pcp = 0, poly = 0, samples = 1;
	uint8_t                 sources = 0;
	bool                    stage_only = false;
};

struct Normalized {
	Fields      fields;
	std::string key;
	std::string kind;
	uint64_t    program = 0;
	const char* form    = "";
};

struct Program {
	std::map<std::string, const Fields*> recorded;
	std::map<std::string, const Fields*> prepared;
};

struct FieldTally {
	uint32_t programs = 0;
	uint64_t keys     = 0;
	uint64_t saved    = 0;
	std::vector<uint64_t> examples;
};

std::string StageKind(const ManifestModule& module) {
	switch (module.stage) {
		case ShaderType::Compute: return "cs";
		case ShaderType::Pixel: return "ps";
		case ShaderType::Vertex: return "vs";
		case ShaderType::Mesh: return "ms";
		default: return "other";
	}
}

struct StrideSlot {
	std::string        kind;
	std::set<uint32_t> values;
};

std::string StrideSlotKind(const IR::ResourcePlan& plan, const IR::ResourceSpecialization& shape, uint32_t index) {
	if (index >= plan.info.buffers.size()) {
		const auto root = index < shape.buffers.size() ? shape.buffers[index].indirect_root : UINT32_MAX;
		return root < plan.info.buffers.size() ? "indirect-child" : "child-without-root";
	}
	const auto& buffer   = plan.info.buffers[index];
	const auto* source   = buffer.source < plan.descriptor_sources.size() ? &plan.descriptor_sources[buffer.source] : nullptr;
	const bool  indirect = source != nullptr && source->indirect_descriptor.has_value();
	std::string kind     = indirect ? "indirect"
	                       : buffer.indirect_root != IR::BufferResource::NoIndirectBuffer || !buffer.indirect_resources.empty()
	                           ? "indirect-root"
	                           : "direct";
	kind += index < plan.buffer_vector_access.size() && plan.buffer_vector_access[index] ? "/vector" : "/scalar";
	if (index < plan.buffer_feeds_descriptors.size() && plan.buffer_feeds_descriptors[index]) kind += "/feeds";
	if (buffer.formatted) kind += "/formatted";
	if (indirect) {
		const auto& table = *source->indirect_descriptor;
		if (table.table_scalar) kind += "/table-scalar";
		if (table.selector) kind += "/selector";
		if (table.pointer_table) kind += "/pointer";
		if (table.table_array) kind += "/array";
		if (table.indexed) kind += "/indexed";
	}
	return kind;
}

struct Census {
	std::unordered_map<uint64_t, std::vector<uint32_t>> code;
	std::map<std::pair<uint64_t, bool>, std::map<uint32_t, StrideSlot>> stride_slots;
	std::mutex                                          mutex;
	std::unordered_map<uint64_t, RawModule>             modules;
	std::unordered_map<uint64_t, PipeRecord>            pipes;
	std::unordered_set<uint64_t>                        contents;
	std::atomic<uint32_t>                               files_loaded {0}, files_duplicate {0}, files_failed {0};

	void Load(const std::string& path, uint8_t source) {
		const auto bytes = ReadFile(path);
		if (bytes.empty()) return;
		const auto digest = XXH3_64bits(bytes.data(), bytes.size());
		{
			std::scoped_lock lock(mutex);
			if (!contents.insert(digest ^ source).second) {
				++files_duplicate;
				return;
			}
		}
		PipelineManifest manifest;
		uint32_t         skipped = 0;
		if (!LoadManifest(bytes, manifest, &skipped)) {
			++files_failed;
			std::fprintf(stderr, "census: %s does not load\n", path.c_str());
			return;
		}
		std::vector<uint64_t>                                 ids(manifest.modules.size());
		std::vector<std::pair<uint64_t, ManifestModule*>>     fresh;
		for (size_t i = 0; i < manifest.modules.size(); ++i) {
			auto& module = manifest.modules[i];
			NormalizeManifestInput(module);
			const auto text = KeyText(module);
			ids[i]          = XXH3_64bits(text.data(), text.size());
			fresh.emplace_back(ids[i], &module);
		}
		std::vector<std::pair<uint64_t, PipeRecord>> records;
		for (const auto& pipeline: manifest.pipelines) {
			PipeRecord record;
			for (size_t s = 0; s < 4; ++s)
				record.stages[s] = pipeline.stages[s] < ids.size() ? ids[pipeline.stages[s]] : 0;
			const auto& p  = pipeline.key.static_params;
			record.neg     = p.negative_one_to_one;
			record.clip    = p.depth_clip_enable;
			record.mhull   = p.merged_hull != 0;
			record.pvlast  = p.provoking_vtx_last;
			record.sshade  = p.sample_shading_enable;
			record.a2c     = p.alpha_to_coverage_enable;
			record.pcp     = p.patch_control_points;
			record.poly    = static_cast<uint32_t>(p.polygon_mode);
			record.samples = p.samples;
			const auto text = fmt::format("{:x}.{:x}.{:x}.{:x}.{}{}{}{}{}{}.{}.{}.{}", record.stages[0], record.stages[1],
			                              record.stages[2], record.stages[3], record.neg, record.clip, record.mhull,
			                              record.pvlast, record.sshade, record.a2c, record.pcp, record.poly, record.samples);
			records.emplace_back(XXH3_64bits(text.data(), text.size()), record);
		}
		if (source == Prepared) {
			std::vector<GraphicsPipelineKey> keys;
			for (const auto& pipeline: manifest.pipelines) {
				const bool generic = std::ranges::any_of(pipeline.stages, [&](uint32_t stage) {
					return stage < manifest.modules.size() && manifest.modules[stage].generic_graphics;
				});
				if (generic && pipeline.key.static_params.patch_control_points == 0 &&
				    pipeline.stages[1] == ManifestPipeline::NoStage)
					keys.push_back(pipeline.key);
			}
			const auto states = ChooseStageLibraryStates(keys);
			const auto stage_library = [&](size_t slot, uint64_t id, const GraphicsPipelineKey& state) {
				PipeRecord record;
				if (id != 0) record.stages[slot] = id;
				const auto& p     = state.static_params;
				record.neg        = p.negative_one_to_one;
				record.clip       = p.depth_clip_enable;
				record.mhull      = p.merged_hull != 0;
				record.pvlast     = p.provoking_vtx_last;
				record.sshade     = p.sample_shading_enable;
				record.a2c        = p.alpha_to_coverage_enable;
				record.poly       = static_cast<uint32_t>(p.polygon_mode);
				record.samples    = p.samples;
				record.stage_only = true;
				const auto text   = fmt::format("stage.{}.{:x}.{}{}{}{}{}{}.{}.{}", slot, id, record.neg, record.clip,
				                                record.mhull, record.pvlast, record.sshade, record.a2c, record.poly,
				                                record.samples);
				records.emplace_back(XXH3_64bits(text.data(), text.size()), record);
			};
			for (size_t i = 0; i < manifest.modules.size(); ++i) {
				const auto& module = manifest.modules[i];
				if (!module.generic_graphics) continue;
				const bool pixel = module.stage == ShaderType::Pixel;
				if (!pixel && module.stage != ShaderType::Vertex && module.stage != ShaderType::Mesh) continue;
				for (const auto& state: pixel ? states.fragment : states.pre_rasterization)
					stage_library(pixel ? 3 : 0, ids[i], state);
			}
			for (const auto& state: states.fragment) stage_library(3, 0, state);
		}
		std::scoped_lock lock(mutex);
		for (auto& [id, module]: fresh) {
			auto [slot, inserted] = modules.try_emplace(id);
			if (inserted) slot->second.module = std::move(*module);
			slot->second.sources |= source;
		}
		for (auto& [id, record]: records) {
			auto [slot, inserted] = pipes.try_emplace(id, record);
			slot->second.sources |= source;
		}
		++files_loaded;
		std::fprintf(stderr, "census: %s: %zu modules, %zu pipelines\n", path.c_str(), manifest.modules.size(),
		             manifest.pipelines.size());
	}
};

}

int RunKeyCensus(int argc, char** argv) {
	std::vector<std::string> stores, recorded_paths, prepared_paths;
	std::string              programs_path, dump_path;
	uint32_t                 threads = 4, list = 0;
	bool                     dynamic_clip = true;
	bool                     strides = false;
	const auto add_paths = [](std::vector<std::string>& into, const std::string& arg) {
		if (!arg.empty() && arg[0] == '@') {
			std::ifstream in(arg.substr(1));
			for (std::string line; std::getline(in, line);)
				if (!line.empty()) into.push_back(line);
		} else {
			into.push_back(arg);
		}
	};
	for (int i = 2; i < argc; ++i) {
		const std::string_view arg = argv[i];
		if (arg == "--store" && i + 1 < argc) stores.emplace_back(argv[++i]);
		else if (arg == "--prepared" && i + 1 < argc) add_paths(prepared_paths, argv[++i]);
		else if (arg == "--programs" && i + 1 < argc) programs_path = argv[++i];
		else if (arg == "--dump" && i + 1 < argc) dump_path = argv[++i];
		else if (arg == "--threads" && i + 1 < argc) threads = std::max(1u, static_cast<uint32_t>(std::stoul(argv[++i])));
		else if (arg == "--list" && i + 1 < argc) list = static_cast<uint32_t>(std::stoul(argv[++i]));
		else if (arg == "--static-depth-clip") dynamic_clip = false;
		else if (arg == "--strides") strides = true;
		else add_paths(recorded_paths, std::string(arg));
	}
	if (stores.empty() || recorded_paths.empty()) {
		std::fprintf(stderr, "usage: kyty_variant_bench --census --store CODE [--store CODE]... [--threads N] [--list N] "
		                     "[--prepared KPM|@LIST]... [--programs LIST] [--dump TSV] [--static-depth-clip] [--strides] KPM|@LIST...\n");
		return 2;
	}
	IR::ConfigureRecompiler();
	IR::SetRuntimeImageTableLimit(262144u);
	SetDynamicDepthClip(dynamic_clip);
	Census census;
	for (const auto& store: stores) ReadCodeStore(ReadFile(store), census.code);
	std::vector<std::pair<std::string, uint8_t>> jobs;
	for (const auto& path: recorded_paths) jobs.emplace_back(path, Recorded);
	for (const auto& path: prepared_paths) jobs.emplace_back(path, Prepared);
	{
		std::atomic<size_t>      next {0};
		std::vector<std::thread> pool;
		for (uint32_t t = 0; t < threads; ++t)
			pool.emplace_back([&] {
				for (size_t j; (j = next++) < jobs.size();) census.Load(jobs[j].first, jobs[j].second);
			});
		for (auto& thread: pool) thread.join();
	}
	std::fprintf(stderr, "census: %u manifests loaded, %u identical skipped, %u failed; %zu raw modules, %zu pipelines, "
	             "%zu code blobs\n", census.files_loaded.load(), census.files_duplicate.load(), census.files_failed.load(),
	             census.modules.size(), census.pipes.size(), census.code.size());

	std::unordered_map<uint64_t, Normalized> normalized;
	std::map<uint64_t, std::vector<uint64_t>> compute_groups;
	for (auto& [id, raw]: census.modules) {
		auto& module = raw.module;
		auto& out    = normalized[id];
		out.kind     = StageKind(module);
		out.program  = module.ProgramHash();
		if (module.stage == ShaderType::Compute) {
			auto bare           = module;
			bare.specialization = {};
			const auto text     = KeyText(bare);
			compute_groups[XXH3_64bits(text.data(), text.size())].push_back(id);
			continue;
		}
		ManifestModule key = module;
		if (module.generic_graphics) {
			key.specialization = {};
			out.form           = "generic";
		} else if (ManifestServedByGenericForm(module)) {
			key      = ManifestGenericForm(module);
			out.form = "generic";
		} else {
			out.form = ManifestHasGenericForm(module) ? "exact-rb-rs" : "exact";
		}
		NormalizeManifestInput(key);
		out.key = KeyText(key);
	}
	std::vector<std::vector<uint64_t>*> groups;
	for (auto& [group, ids]: compute_groups) groups.push_back(&ids);
	std::atomic<uint32_t> untranslated {0}, unfit {0}, translated {0};
	{
		std::atomic<size_t>      next {0};
		std::vector<std::thread> pool;
		for (uint32_t t = 0; t < threads; ++t)
			pool.emplace_back([&] {
				for (size_t g; (g = next++) < groups.size();) {
					const auto& ids   = *groups[g];
					const auto& first = census.modules.at(ids.front()).module;
					std::optional<IR::ResourcePlan> plan;
					std::optional<Recompiler::TranslateResult> program;
					if (const auto text = census.code.find(first.code_hash); text != census.code.end()) {
						try {
							auto  input   = std::get<ShaderComputeInputInfo>(first.input);
							auto  options = StageCompileOptions(input, 0u);
							const std::vector<uint32_t> user_data(first.user_data_count);
							options.shader_hash                 = first.ProgramHash();
							options.user_data                   = user_data;
							options.native_ray_tracing          = true;
							options.dump_ir                     = false;
							options.runtime_buffer_descriptors  = first.runtime_buffers;
							options.runtime_sampler_descriptors = first.runtime_samplers;
							auto source = Recompiler::PrepareShaderSource(text->second, options);
							if (source.unsupported_call_pc == UINT32_MAX &&
							    (source.calls.empty() || Recompiler::LinkShaderSource(source, first.function_code))) {
								program = Recompiler::TranslateProgram(source.linked ? source.linked->decoded : source.decoded,
								                                       options);
								plan    = IR::ExtractResourcePlan(program->program);
							}
						} catch (const std::exception&) {
							plan.reset();
						}
					}
					std::vector<std::pair<uint64_t, std::string>> keys;
					std::map<uint32_t, StrideSlot>               slots;
					for (const auto id: ids) {
						auto        module = census.modules.at(id).module;
						const char* form   = "untranslated";
						if (plan) {
							std::string refusal;
							if (ResolveManifestSpecialization(module, program->program, *plan, module.specialization, refusal)) {
								form = "normalized";
							} else {
								form = "unfit";
							}
						}
						if (strides && (census.modules.at(id).sources & Recorded) && std::string_view(form) != "unfit") {
							for (uint32_t b = 0; b < module.specialization.buffers.size(); ++b) {
								auto& slot = slots[b];
								if (slot.kind.empty())
									slot.kind = plan ? StrideSlotKind(*plan, module.specialization, b) : "untranslated";
								slot.values.insert(module.specialization.buffers[b].packed_stride);
							}
						}
						NormalizeManifestInput(module);
						keys.emplace_back(id, std::string(form) + "\n" + KeyText(module));
					}
					(plan ? translated : untranslated) += 1;
					std::scoped_lock lock(census.mutex);
					if (strides) {
						auto& program_slots = census.stride_slots[{first.ProgramHash(), first.runtime_buffers}];
						for (auto& [b, slot]: slots) {
							auto& into = program_slots[b];
							if (into.kind.empty()) into.kind = slot.kind;
							into.values.insert(slot.values.begin(), slot.values.end());
						}
					}
					for (auto& [id, text]: keys) {
						auto&      out  = normalized.at(id);
						const auto line = text.find('\n');
						const auto form = text.substr(0, line);
						out.form        = form == "normalized" ? "normalized" : form == "unfit" ? "unfit" : "untranslated";
						if (form == "unfit") ++unfit;
						out.key = text.substr(line + 1);
					}
				}
			});
		for (auto& thread: pool) thread.join();
	}
	std::fprintf(stderr, "census: %zu compute translation groups (%u translated, %u without code or translation), %u "
	             "recorded recipes that do not fit their program\n", groups.size(), translated.load(),
	             untranslated.load(), unfit.load());

	std::map<std::pair<std::string, uint64_t>, Program> programs;
	std::map<std::string, std::map<std::string, uint32_t>> forms;
	for (auto& [id, out]: normalized) {
		out.fields = FieldsOf(out.key);
		const auto  serial = Serialize(out.fields);
		const auto  sources = census.modules.at(id).sources;
		auto&       program = programs[{out.kind, out.program}];
		const bool  fits    = std::string_view(out.form) != "unfit";
		if (fits && (sources & Recorded)) program.recorded.emplace(serial, &out.fields);
		if (fits && (sources & Prepared)) program.prepared.emplace(serial, &out.fields);
		if (sources & Recorded) forms[out.kind][out.form]++;
	}
	std::deque<Fields> library_fields;
	for (const auto& [id, pipe]: census.pipes) {
		const auto stage = [&](size_t s) -> const Normalized* {
			const auto found = pipe.stages[s] != 0 ? normalized.find(pipe.stages[s]) : normalized.end();
			return found != normalized.end() ? &found->second : nullptr;
		};
		const auto* first = stage(0);
		const auto* pixel = stage(3);
		if (pipe.stage_only && ((pipe.stages[0] != 0 && first == nullptr) || (pipe.stages[3] != 0 && pixel == nullptr)))
			continue;
		if (first != nullptr) {
			Fields pr;
			Prefixed(pr, first->kind + ":", first->fields);
			if (const auto* hull = stage(1)) Prefixed(pr, "hs:", hull->fields);
			if (const auto* domain = stage(2)) Prefixed(pr, "ds:", domain->fields);
			pr["neg"]    = pipe.neg ? "1" : "0";
			if (!DynamicDepthClip()) pr["noclip"] = pipe.clip ? "0" : "1";
			pr["pcp"]    = std::to_string(pipe.pcp);
			pr["mhull"]  = pipe.mhull ? "1" : "0";
			pr["pvlast"] = pipe.pvlast ? "1" : "0";
			pr["poly"]   = std::to_string(pipe.poly);
			if (pipe.pcp != 0 && pipe.stages[1] == 0 && pixel != nullptr) {
				for (const char* name: {"in", "custom", "param"}) {
					const auto found = pixel->fields.find(name);
					pr[std::string("rect:") + name] = found != pixel->fields.end() ? found->second : "";
				}
			}
			auto& fields  = library_fields.emplace_back(std::move(pr));
			auto& program = programs[{"pr", first->program}];
			if (pipe.sources & Recorded) program.recorded.emplace(Serialize(fields), &fields);
			if (pipe.sources & Prepared) program.prepared.emplace(Serialize(fields), &fields);
		}
		if (pipe.stage_only && first != nullptr) continue;
		Fields fs;
		if (pixel != nullptr) Prefixed(fs, "ps:", pixel->fields);
		const bool reads_samples = pixel != nullptr && (pixel->fields.contains("sample") || pixel->fields.contains("sshade"));
		if (pipe.sshade || reads_samples) {
			fs["ms"]     = std::to_string(pipe.samples);
			fs["sshade"] = pipe.sshade ? "1" : "0";
			fs["a2c"]    = pipe.a2c ? "1" : "0";
		}
		auto& fields  = library_fields.emplace_back(std::move(fs));
		auto& program = programs[{"fs", pixel != nullptr ? pixel->program : 0}];
		if (pipe.sources & Recorded) program.recorded.emplace(Serialize(fields), &fields);
		if (pipe.sources & Prepared) program.prepared.emplace(Serialize(fields), &fields);
	}

	const auto varying = [](const std::map<std::string, const Fields*>& keys) {
		std::set<std::string> names;
		for (const auto& [serial, fields]: keys)
			for (const auto& [name, value]: *fields) names.insert(name);
		std::vector<std::pair<std::string, uint32_t>> result;
		for (const auto& name: names) {
			std::set<std::string> values, projected;
			for (const auto& [serial, fields]: keys) {
				const auto found = fields->find(name);
				values.insert(found != fields->end() ? found->second : std::string("\x01"));
				projected.insert(Serialize(*fields, name));
			}
			if (values.size() > 1) result.emplace_back(name, static_cast<uint32_t>(keys.size() - projected.size()));
		}
		std::set<std::string> groups;
		for (const auto& [name, saved]: result)
			if (GroupOf(name) != name) groups.insert(GroupOf(name));
		for (const auto& group: groups) {
			std::set<std::string> projected;
			for (const auto& [serial, fields]: keys) projected.insert(SerializeWithoutGroup(*fields, group));
			result.emplace_back(group, static_cast<uint32_t>(keys.size() - projected.size()));
		}
		return result;
	};
	std::map<std::string, std::map<std::string, FieldTally>> tallies;
	std::map<std::string, std::array<uint64_t, 4>>            totals;
	std::ofstream                                             dump;
	if (!dump_path.empty()) dump.open(dump_path);
	for (const auto& [id, program]: programs) {
		const auto& [kind, hash] = id;
		if (program.recorded.empty()) continue;
		auto& total = totals[kind];
		total[0]++;
		total[1] += program.recorded.size();
		if (program.recorded.size() < 2) continue;
		total[2]++;
		total[3] += program.recorded.size() - 1;
		const auto fields = varying(program.recorded);
		std::string line;
		for (const auto& [name, saved]: fields) {
			auto& tally = tallies[kind][name];
			tally.programs++;
			tally.keys += program.recorded.size() - 1;
			tally.saved += saved;
			if (tally.examples.size() < list) tally.examples.push_back(hash);
			line += fmt::format("{}{}:{}", line.empty() ? "" : " ", name, saved);
		}
		if (dump.is_open()) dump << fmt::format("{}\t{:016x}\t{}\t{}\n", kind, hash, program.recorded.size(), line);
	}
	std::printf("key census: %u manifests (%u identical skipped), %zu raw modules, %zu pipelines\n",
	            census.files_loaded.load(), census.files_duplicate.load(), census.modules.size(), census.pipes.size());
	std::printf("%-4s %9s %9s %10s %12s  forms\n", "kind", "programs", "keys", "multi-key", "extra keys");
	for (const auto& [kind, total]: totals) {
		std::string form_text;
		for (const auto& [form, count]: forms[kind]) form_text += fmt::format(" {}={}", form, count);
		std::printf("%-4s %9llu %9llu %10llu %12llu %s\n", kind.c_str(), static_cast<unsigned long long>(total[0]),
		            static_cast<unsigned long long>(total[1]), static_cast<unsigned long long>(total[2]),
		            static_cast<unsigned long long>(total[3]), form_text.c_str());
	}
	struct Row {
		std::string kind, name;
		FieldTally  tally;
	};
	std::vector<Row> rows;
	for (const auto& [kind, by_field]: tallies)
		for (const auto& [name, tally]: by_field) rows.push_back({kind, name, tally});
	std::ranges::sort(rows, [](const Row& a, const Row& b) {
		return std::tie(b.tally.saved, b.tally.keys, b.tally.programs) < std::tie(a.tally.saved, a.tally.keys, a.tally.programs);
	});
	std::printf("fields that vary between recorded keys of one program, by compiles saved if that field alone became data\n");
	std::printf("%-4s %-22s %9s %12s %10s\n", "kind", "field", "programs", "their extra", "saved");
	for (const auto& row: rows) {
		std::string examples;
		for (const auto hash: row.tally.examples) examples += fmt::format(" {:016x}", hash);
		std::printf("%-4s %-22s %9u %12llu %10llu%s\n", row.kind.c_str(), row.name.c_str(), row.tally.programs,
		            static_cast<unsigned long long>(row.tally.keys), static_cast<unsigned long long>(row.tally.saved),
		            examples.c_str());
	}

	if (strides) {
		std::map<std::string, std::pair<std::set<uint64_t>, uint32_t>> by_kind;
		std::map<std::string, std::vector<std::string>>                 examples;
		std::set<uint64_t>                                              varying_programs;
		for (const auto& [program, slots]: census.stride_slots) {
			const auto hash = program.first;
			std::set<std::string> kinds;
			for (const auto& [b, slot]: slots) {
				if (slot.values.size() < 2) continue;
				kinds.insert(slot.kind);
				by_kind[slot.kind].second++;
				if (examples[slot.kind].size() < list) {
					std::string values;
					for (const auto value: slot.values) values += fmt::format("{}{:#x}", values.empty() ? "" : ",", value);
					examples[slot.kind].push_back(fmt::format("{:016x}#{}={}", hash, b, values));
				}
			}
			for (const auto& kind: kinds) by_kind[kind].first.insert(hash);
			if (!kinds.empty()) varying_programs.insert(hash);
		}
		std::printf("compute buffer slots whose stride word varies between keys of one program and rb mode: %zu programs\n",
		            varying_programs.size());
		std::printf("%-56s %9s %7s\n", "slot kind", "programs", "slots");
		for (const auto& [kind, count]: by_kind) {
			std::printf("%-56s %9zu %7u\n", kind.c_str(), count.first.size(), count.second);
			for (const auto& example: examples[kind]) std::printf("    %s\n", example.c_str());
		}
	}

	if (!programs_path.empty()) {
		std::ifstream in(programs_path);
		std::map<std::string, uint32_t> causes;
		uint32_t                        listed = 0;
		std::printf("listed programs: recorded keys, prepared keys, recorded keys not prepared, and why\n");
		for (std::string line; std::getline(in, line);) {
			const auto space = line.find(' ');
			if (space == std::string::npos) continue;
			auto       kind = line.substr(0, space);
			const auto hash = std::stoull(line.substr(space + 1), nullptr, 16);
			if (kind == "compute") kind = "cs";
			std::vector<std::pair<std::string, uint64_t>> views {{kind, hash}};
			if (kind == "fs") views.emplace_back("ps", hash);
			if (kind == "pr") {
				views.emplace_back("vs", hash);
				views.emplace_back("ms", hash);
			}
			std::string text, cause;
			for (const auto& view: views) {
				const auto found = programs.find(view);
				if (found == programs.end()) continue;
				const auto& program = found->second;
				uint32_t    missing = 0;
				std::map<std::string, uint32_t> differing;
				for (const auto& [serial, fields]: program.recorded) {
					if (program.prepared.contains(serial)) continue;
					++missing;
					size_t                   best = SIZE_MAX;
					std::vector<std::string> best_names;
					for (const auto& [other_serial, other]: program.prepared) {
						std::vector<std::string> names;
						std::set<std::string>    all;
						for (const auto& [name, value]: *fields) all.insert(name);
						for (const auto& [name, value]: *other) all.insert(name);
						for (const auto& name: all) {
							const auto a = fields->find(name);
							const auto b = other->find(name);
							if ((a == fields->end()) != (b == other->end()) || (a != fields->end() && a->second != b->second))
								names.push_back(name);
						}
						if (names.size() < best) {
							best       = names.size();
							best_names = std::move(names);
						}
					}
					for (const auto& name: best_names) differing[name]++;
				}
				std::string diff;
				for (const auto& [name, count]: differing) diff += fmt::format("{}{}", diff.empty() ? "" : ",", name);
				std::string vary;
				for (const auto& [name, saved]: varying(program.recorded))
					vary += fmt::format("{}{}", vary.empty() ? "" : ",", name);
				text += fmt::format(" [{} rec={} prep={} miss={} nearest-diff={} varies={}]", view.first,
				                    program.recorded.size(), program.prepared.size(), missing, diff.empty() ? "-" : diff,
				                    vary.empty() ? "-" : vary);
				const bool cause_view = views.size() == 1 || view.first != kind;
				if (cause.empty() && cause_view) {
					cause = program.recorded.empty()   ? "never-recorded"
					        : program.prepared.empty() ? "not-prepared"
					        : missing == 0             ? "recorded-keys-all-prepared"
					                                   : (diff.empty() ? "differs" : diff);
				}
			}
			if (cause.empty()) cause = kind == "fs" && hash == 0 ? "fs-without-pixel-shader" : "never-recorded";
			causes[cause]++;
			++listed;
			std::printf("%s %016llx cause=%s%s\n", kind.c_str(), static_cast<unsigned long long>(hash), cause.c_str(),
			            text.c_str());
		}
		std::printf("listed programs by cause (%u):\n", listed);
		std::vector<std::pair<uint32_t, std::string>> order;
		for (const auto& [cause, count]: causes) order.emplace_back(count, cause);
		std::ranges::sort(order, std::greater {});
		for (const auto& [count, cause]: order) std::printf("  %4u %s\n", count, cause.c_str());
	}
	return 0;
}
