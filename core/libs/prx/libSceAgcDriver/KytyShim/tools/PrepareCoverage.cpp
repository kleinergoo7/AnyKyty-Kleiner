#include "ComputePrepare.h"

#include "common/fallback.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/recompiler/ir/passes/ResourceTracking.h"
#include "graphics/shader/shaderCompiler.h"

#include <fmt/format.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <zstd.h>

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

bool DryRunSpecialization(const ManifestModule& recipe, const IR::Program& program, const IR::ResourcePlan& plan,
                          bool runtime_stride, IR::ResourceSpecialization& specialization, std::string& refusal);

namespace {

using CodeStore = std::unordered_map<uint64_t, std::vector<uint32_t>>;
using State     = std::array<uint32_t, 7>;

struct Programs {
	std::map<uint64_t, std::vector<State>> states;
	size_t                                 rows = 0;
};

bool ReadFunctions(const char* path, std::vector<std::vector<uint32_t>>& functions) {
	if (path == nullptr) return true;
	std::ifstream file(path, std::ios::binary);
	for (uint32_t words = 0; file.read(reinterpret_cast<char*>(&words), sizeof(words));) {
		if (words == 0 || words > 16 * 1024 * 1024) return false;
		auto& function = functions.emplace_back(words);
		if (!file.read(reinterpret_cast<char*>(function.data()), static_cast<std::streamsize>(words * sizeof(uint32_t))))
			return false;
	}
	return file.eof() && file.gcount() == 0;
}

bool ReadRecipes(const char* path, Programs& programs) {
	std::ifstream in(path);
	std::string   line;
	if (!std::getline(in, line)) return false;
	const bool per_program = line == "kyty compute recipes 2";
	if (!per_program && line != "kyty compute recipes 1") return false;
	while (std::getline(in, line)) {
		if (line.empty()) continue;
		const auto space = line.find(' ');
		if (space != 16u) return false;
		uint64_t hash = 0;
		if (!ManifestText::ParseNumber(std::string_view(line).substr(0, 16), hash, 16)) return false;
		auto& states = programs.states[hash];
		for (const auto part: ManifestText::Split(std::string_view(line).substr(17), ';')) {
			std::istringstream fields {std::string(part)};
			State              state {};
			for (auto& value: state) {
				if (!(fields >> value)) return false;
			}
			++programs.rows;
			if (std::ranges::find(states, state) == states.end()) states.push_back(state);
		}
	}
	return true;
}

ComputeHeader HeaderOf(const State& state) {
	return {.threads = {state[0], state[1], state[2]}, .rsrc1 = state[3], .rsrc2 = state[4], .modifier = state[5],
	        .scratch = state[6]};
}

struct Built {
	bool                       ok = false;
	std::string                refusal;
	IR::ResourceSpecialization specialization;
};

Built BuildKey(const ManifestModule& module, std::span<const uint32_t> code, bool runtime_stride) {
	Built out;
	auto  input              = std::get<ShaderComputeInputInfo>(module.input);
	input.host_subgroup_size = 32;
	const std::vector<uint32_t> user_data(module.user_data_count);
	Recompiler::CompileOptions options;
	options.wave_size                   = input.wave_size;
	options.shader_hash                 = module.ProgramHash();
	options.dump_ir                     = false;
	options.user_data                   = user_data;
	options.input_info.compute          = &input;
	options.runtime_buffer_descriptors  = module.runtime_buffers;
	options.runtime_sampler_descriptors = module.runtime_samplers;
	if (!Common::Fallback::Run("prepare coverage translation failed", "PrepareCoverage", module.ProgramHash(), 0, true, [&] {
		    auto source = PrepareManifestShader(module, code, options, out.refusal);
		    if (!source) return;
		    auto translated = Recompiler::TranslateProgram(source->linked ? source->linked->decoded : source->decoded, options);
		    const auto plan = IR::ExtractResourcePlan(translated.program);
		    out.ok = DryRunSpecialization(module, translated.program, plan, runtime_stride, out.specialization, out.refusal);
	    })) {
		out.ok      = false;
		out.refusal = "translation";
	}
	static_cast<void>(IR::TakeRuntimeSamplerStop());
	return out;
}

struct DescriptorNeeds {
	bool buffers  = true;
	bool samplers = true;
};

DescriptorNeeds RuntimeDescriptorNeeds(const ManifestModule& module, std::span<const uint32_t> code) {
	DescriptorNeeds needs;
	auto            plain  = module;
	plain.runtime_buffers  = false;
	plain.runtime_samplers = false;
	auto input              = std::get<ShaderComputeInputInfo>(plain.input);
	input.host_subgroup_size = 32;
	const std::vector<uint32_t> user_data(plain.user_data_count);
	Recompiler::CompileOptions options;
	options.wave_size          = input.wave_size;
	options.shader_hash        = plain.ProgramHash();
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &input;
	std::string refusal;
	bool        translated_plan = false;
	const bool  ran = Common::Fallback::Run("prepare coverage translation failed", "PrepareCoverage", plain.ProgramHash(), 1, true, [&] {
		    auto source = PrepareManifestShader(plain, code, options, refusal);
		    if (!source) return;
		    auto translated = Recompiler::TranslateProgram(source->linked ? source->linked->decoded : source->decoded, options);
		    const auto plan = IR::ExtractResourcePlan(translated.program);
		    needs.buffers   = IR::HasIndirectBuffers(plan);
		    needs.samplers  = IR::HasIndirectSamplers(plan);
		    translated_plan = true;
	    });
	const bool sampler_stop = IR::TakeRuntimeSamplerStop();
	if (!ran || !translated_plan) return {.buffers = true, .samplers = true};
	needs.samplers = needs.samplers || sampler_stop;
	return needs;
}

struct Keyed {
	ManifestModule module;
	uint64_t       identity = 0;
};

Keyed KeyOf(ManifestModule module, const IR::ResourceSpecialization& built) {
	NormalizeManifestInput(module);
	module.specialization = built;
	std::vector<uint32_t> state;
	BuildStageStaticKey(std::get<ShaderComputeInputInfo>(module.input), state);
	const auto identity = ManifestModuleIdentity(module, state);
	return {.module = std::move(module), .identity = identity};
}

std::string Text(const ManifestModule& module) {
	PipelineManifest one;
	one.modules.push_back(module);
	const auto bytes = SaveManifest(one);
	std::string text(bytes.begin(), bytes.end());
	const auto at = text.find("\nM ");
	if (at == std::string::npos) return {};
	const auto end = text.find('\n', at + 1u);
	return text.substr(at + 1u, end == std::string::npos ? std::string::npos : end - at - 1u);
}

bool RuntimeStrideBuffers(const ManifestModule& module) {
	return std::ranges::any_of(module.specialization.buffers,
	                           [](const auto& buffer) { return IR::HasRuntimeStride(buffer.packed_stride); });
}

struct Tally {
	size_t                        states            = 0;
	size_t                        states_refused    = 0;
	size_t                        modules           = 0;
	size_t                        modules_recorded  = 0;
	size_t                        modules_max       = 0;
	size_t                        programs          = 0;
	size_t                        programs_prepared = 0;
	size_t                        runtime_states    = 0;
	size_t                        extra_modes       = 0;
	size_t                        extra_descriptors = 0;
	size_t                        extra_shapes      = 0;
	size_t                        dry_run_changed   = 0;
	size_t                        dry_run_refused   = 0;
	size_t                        records           = 0;
	size_t                        hits              = 0;
	size_t                        hits_recorded     = 0;
	size_t                        hits_runtime_buffers = 0;
	size_t                        unused            = 0;
	size_t                        unused_recorded   = 0;
	std::set<uint64_t>            record_keys;
	std::set<uint64_t>            hit_keys;
	std::map<size_t, size_t>      per_state;
	std::map<std::string, size_t> refusals;
	std::map<std::string, size_t> misses;
	std::vector<std::string>      lines;

	void Merge(Tally& other) {
		states += other.states;
		states_refused += other.states_refused;
		modules += other.modules;
		modules_recorded += other.modules_recorded;
		modules_max = std::max(modules_max, other.modules_max);
		programs += other.programs;
		programs_prepared += other.programs_prepared;
		runtime_states += other.runtime_states;
		extra_modes += other.extra_modes;
		extra_descriptors += other.extra_descriptors;
		extra_shapes += other.extra_shapes;
		dry_run_changed += other.dry_run_changed;
		dry_run_refused += other.dry_run_refused;
		records += other.records;
		hits += other.hits;
		hits_recorded += other.hits_recorded;
		hits_runtime_buffers += other.hits_runtime_buffers;
		unused += other.unused;
		unused_recorded += other.unused_recorded;
		record_keys.merge(other.record_keys);
		hit_keys.merge(other.hit_keys);
		for (const auto& [count, states_with]: other.per_state) per_state[count] += states_with;
		for (const auto& [reason, count]: other.refusals) refusals[reason] += count;
		for (const auto& [reason, count]: other.misses) misses[reason] += count;
		lines.insert(lines.end(), other.lines.begin(), other.lines.end());
	}
};

bool SameMode(const ShaderComputeInputInfo& a, const ShaderComputeInputInfo& b) {
	return a.dispatch_thread_dimensions == b.dispatch_thread_dimensions &&
	       a.dispatch_indirect_threads == b.dispatch_indirect_threads;
}

struct Coverage {
	const CodeStore&                                               code;
	const Programs&                                                programs;
	const std::unordered_map<uint64_t, std::vector<ManifestModule>>& records;
	std::span<const std::span<const uint32_t>>                     functions;
	bool                                                           use_records = true;
	bool                                                           list        = false;

	std::string MissReason(const ManifestModule& record, const Keyed& wanted, const std::vector<Keyed>& prepared) const {
		const auto& input = std::get<ShaderComputeInputInfo>(wanted.module.input);
		std::vector<const Keyed*> same_state;
		for (const auto& candidate: prepared) {
			const auto& other = std::get<ShaderComputeInputInfo>(candidate.module.input);
			if (candidate.module.user_data_count == record.user_data_count && SameComputeHeader(input, other))
				same_state.push_back(&candidate);
		}
		if (same_state.empty()) return "static-state";
		std::erase_if(same_state, [&](const Keyed* candidate) {
			return candidate->module.function_code != record.function_code;
		});
		if (same_state.empty()) return "calls:function-code";
		std::erase_if(same_state, [&](const Keyed* candidate) {
			return !SameMode(std::get<ShaderComputeInputInfo>(candidate->module.input), input);
		});
		if (same_state.empty()) return "dispatch-mode";
		std::erase_if(same_state, [&](const Keyed* candidate) {
			return candidate->module.runtime_buffers != record.runtime_buffers ||
			       candidate->module.runtime_samplers != record.runtime_samplers;
		});
		if (same_state.empty()) return "descriptor-mode";
		std::string best;
		int         fewest = 4;
		for (const auto* candidate: same_state) {
			const auto& a = candidate->module.specialization;
			const auto& b = wanted.module.specialization;
			std::string parts;
			int         count = 0;
			if (a.buffers != b.buffers) parts += std::string(count++ ? "+" : "") + "buffers";
			if (a.images != b.images) {
				const bool same_roots = a.images.size() >= b.images.size() &&
				                        std::equal(b.images.begin(), b.images.end(), a.images.begin());
				parts += std::string(count++ ? "+" : "") + (same_roots ? "image-children" : "images");
			}
			if (a.samplers != b.samplers) parts += std::string(count++ ? "+" : "") + "samplers";
			if (count == 0) parts = "push-cursor";
			if (count < fewest) {
				fewest = count;
				best   = parts;
			}
		}
		return best;
	}

	void Run(uint64_t hash, Tally& tally) const {
		const auto text        = code.find(hash);
		const auto program     = programs.states.find(hash);
		const auto recorded_it = records.find(hash);
		static const std::vector<ManifestModule> none;
		const auto& program_records = recorded_it != records.end() ? recorded_it->second : none;
		std::vector<ManifestModule> prepared;
		std::vector<uint8_t>        origin;
		std::string                 refusal;
		if (program != programs.states.end()) {
			++tally.programs;
			for (const auto& state: program->second) {
				++tally.states;
				if (text == code.end()) {
					++tally.states_refused;
					++tally.refusals["no-code"];
					refusal = "no-code";
					continue;
				}
				const auto result = PrepareComputeModules(hash, text->second, HeaderOf(state),
				                                          use_records ? std::span<const ManifestModule>(program_records)
				                                                      : std::span<const ManifestModule>(),
				                                          functions);
				if (result.modules.empty()) {
					++tally.states_refused;
					refusal = result.refusal.starts_with("unsupported") ? "unsupported-instruction" : result.refusal;
					++tally.refusals[refusal];
					continue;
				}
				for (size_t i = 0; i < result.modules.size(); ++i) {
					const auto identity = KeyOf(result.modules[i], result.modules[i].specialization).identity;
					if (std::ranges::any_of(prepared, [&](const ManifestModule& module) {
						    return KeyOf(module, module.specialization).identity == identity;
					    }))
						continue;
					prepared.push_back(result.modules[i]);
					origin.push_back(result.recorded[i]);
					tally.modules_recorded += result.recorded[i];
				}
			}
			std::map<std::pair<uint32_t, std::vector<uint32_t>>, std::vector<const ManifestModule*>> by_state;
			for (const auto& module: prepared) {
				auto input                       = std::get<ShaderComputeInputInfo>(module.input);
				input.host_subgroup_size         = 0;
				input.dispatch_thread_dimensions = false;
				input.dispatch_indirect_threads  = false;
				std::vector<uint32_t> state;
				BuildStageStaticKey(input, state);
				by_state[{module.user_data_count, std::move(state)}].push_back(&module);
			}
			tally.runtime_states += by_state.size();
			for (const auto& [state, modules]: by_state) {
				++tally.per_state[modules.size()];
				tally.modules += modules.size();
				tally.modules_max = std::max(tally.modules_max, modules.size());
				std::set<std::pair<bool, bool>> modes;
				std::set<std::tuple<bool, bool, bool, bool>> descriptors;
				for (const auto* module: modules) {
					const auto& input = std::get<ShaderComputeInputInfo>(module->input);
					modes.emplace(input.dispatch_thread_dimensions, input.dispatch_indirect_threads);
					descriptors.emplace(input.dispatch_thread_dimensions, input.dispatch_indirect_threads,
					                    module->runtime_buffers, module->runtime_samplers);
				}
				tally.extra_modes += modes.size() - 1u;
				tally.extra_descriptors += descriptors.size() - modes.size();
				tally.extra_shapes += modules.size() - descriptors.size();
			}
			if (!prepared.empty()) ++tally.programs_prepared;
		}
		const bool runtime_stride = std::ranges::any_of(prepared, RuntimeStrideBuffers) ||
		                            std::ranges::any_of(program_records, RuntimeStrideBuffers);
		std::vector<Keyed> keyed;
		std::unordered_map<uint64_t, size_t> by_identity;
		for (size_t i = 0; i < prepared.size(); ++i) {
			const auto built = BuildKey(prepared[i], text->second, runtime_stride);
			if (!built.ok) {
				++tally.dry_run_refused;
				keyed.push_back(KeyOf(prepared[i], prepared[i].specialization));
				continue;
			}
			if (!(built.specialization == prepared[i].specialization)) ++tally.dry_run_changed;
			keyed.push_back(KeyOf(prepared[i], built.specialization));
			by_identity.try_emplace(keyed.back().identity, i);
		}
		std::vector<uint8_t> used(prepared.size(), 0u);
		for (const auto& record: program_records) {
			++tally.records;
			std::string reason;
			if (text == code.end()) {
				reason = "no-code";
			} else if (record.back_hash != 0) {
				reason = "calls";
			} else if (program == programs.states.end()) {
				reason = "no-header-recipe";
			} else if (prepared.empty()) {
				reason = "prepare-refused:" + refusal;
			}
			if (!reason.empty()) {
				++tally.misses[reason];
				if (list) tally.lines.push_back(fmt::format("miss {:016x} {}", hash, reason));
				continue;
			}
			auto requested = record;
			if (requested.runtime_buffers || requested.runtime_samplers) {
				const auto needs           = RuntimeDescriptorNeeds(record, text->second);
				requested.runtime_buffers  = requested.runtime_buffers && needs.buffers;
				requested.runtime_samplers = requested.runtime_samplers && needs.samplers;
			}
			const auto built = BuildKey(requested, text->second, runtime_stride);
			if (!built.ok) {
				reason = "record-" + built.refusal;
				++tally.misses[reason];
				if (list) tally.lines.push_back(fmt::format("miss {:016x} {} {}", hash, reason, Text(requested)));
				continue;
			}
			const auto wanted = KeyOf(requested, built.specialization);
			tally.record_keys.insert(wanted.identity);
			const auto found = by_identity.find(wanted.identity);
			if (found != by_identity.end()) {
				++tally.hits;
				tally.hits_recorded += origin[found->second];
				tally.hit_keys.insert(wanted.identity);
				used[found->second] = 1u;
				continue;
			}
			const bool listed_buffers = std::ranges::any_of(
			    std::views::iota(size_t {0}, wanted.module.specialization.buffers.size()), [&](size_t index) {
				    const auto root = wanted.module.specialization.buffers[index].indirect_root;
				    return root != IR::BufferResource::NoIndirectBuffer && root < index;
			    });
			if (listed_buffers && !requested.runtime_buffers && !requested.runtime_samplers) {
				const auto& input  = std::get<ShaderComputeInputInfo>(wanted.module.input);
				const auto  served = std::ranges::find_if(keyed, [&](const Keyed& candidate) {
					const auto& other = std::get<ShaderComputeInputInfo>(candidate.module.input);
					return candidate.module.runtime_buffers && !candidate.module.runtime_samplers &&
					       candidate.module.user_data_count == record.user_data_count &&
					       candidate.module.function_code == record.function_code && SameComputeHeader(input, other) &&
					       SameMode(input, other) &&
					       candidate.module.specialization.images == wanted.module.specialization.images &&
					       candidate.module.specialization.samplers == wanted.module.specialization.samplers;
				});
				if (served != keyed.end()) {
					++tally.hits;
					++tally.hits_runtime_buffers;
					tally.hit_keys.insert(wanted.identity);
					used[static_cast<size_t>(served - keyed.begin())] = 1u;
					continue;
				}
			}
			reason = MissReason(requested, wanted, keyed);
			++tally.misses[reason];
			if (list) {
				tally.lines.push_back(fmt::format("miss {:016x} {} {}", hash, reason, Text(wanted.module)));
				for (const auto& candidate: keyed)
					tally.lines.push_back(fmt::format("  prepared {:016x} {}", hash, Text(candidate.module)));
			}
		}
		for (size_t i = 0; i < prepared.size(); ++i) {
			if (used[i] != 0u) continue;
			++tally.unused;
			tally.unused_recorded += origin[i];
			if (list) {
				tally.lines.push_back(fmt::format("unused {:016x} {}", hash, Text(keyed[i].module)));
			}
		}
	}
};

}

int RunPrepareCoverage(int argc, char** argv) {
	if (argc < 5) {
		std::fprintf(stderr, "usage: kyty_variant_bench --prepare-coverage MANIFEST CODE RECIPES [--threads N] "
		                     "[--functions PATH] [--no-records] [--list]\n");
		return 2;
	}
	uint32_t    threads        = 1;
	const char* functions_path = nullptr;
	bool        use_records    = true;
	bool        list           = false;
	for (int i = 5; i < argc; ++i) {
		const std::string_view arg = argv[i];
		if (arg == "--threads" && i + 1 < argc) threads = static_cast<uint32_t>(std::stoul(argv[++i]));
		else if (arg == "--functions" && i + 1 < argc) functions_path = argv[++i];
		else if (arg == "--no-records") use_records = false;
		else if (arg == "--list") list = true;
		else return 2;
	}
	IR::ConfigureRecompiler();
	const auto read = [](const char* path) {
		std::ifstream        in(path, std::ios::binary);
		std::vector<uint8_t> bytes {std::istreambuf_iterator<char>(in), {}};
		return bytes;
	};
	PipelineManifest manifest;
	uint32_t         skipped = 0;
	if (!LoadManifest(read(argv[2]), manifest, &skipped)) return 3;
	CodeStore code;
	{
		const auto store = read(argv[3]);
		for (size_t at = 8; at + 16 <= store.size();) {
			uint64_t digest = 0;
			uint32_t words  = 0;
			uint32_t packed = 0;
			std::memcpy(&digest, store.data() + at, 8);
			std::memcpy(&words, store.data() + at + 8, 4);
			std::memcpy(&packed, store.data() + at + 12, 4);
			at += 16;
			if (at + packed > store.size()) return 3;
			std::vector<uint32_t> text(words);
			if (ZSTD_decompress(text.data(), words * 4ull, store.data() + at, packed) != words * 4ull) return 3;
			code.emplace(digest, std::move(text));
			at += packed;
		}
	}
	Programs programs;
	if (!ReadRecipes(argv[4], programs)) return 3;
	std::vector<std::vector<uint32_t>> function_words;
	if (!ReadFunctions(functions_path, function_words)) return 3;
	const std::vector<std::span<const uint32_t>> function_spans(function_words.begin(), function_words.end());
	std::unordered_map<uint64_t, std::vector<ManifestModule>> records;
	for (auto& module: manifest.modules) {
		if (module.stage == ShaderType::Compute) records[module.ProgramHash()].push_back(std::move(module));
	}
	std::set<uint64_t> hashes;
	for (const auto& [hash, states]: programs.states) hashes.insert(hash);
	for (const auto& [hash, rows]: records) hashes.insert(hash);
	const std::vector<uint64_t> order(hashes.begin(), hashes.end());
	const Coverage            coverage {.code = code, .programs = programs, .records = records,
	                                    .functions = function_spans, .use_records = use_records, .list = list};
	std::atomic<size_t>       next {0};
	std::vector<Tally>        tallies(std::max(threads, 1u));
	std::vector<std::thread>  workers;
	for (auto& tally: tallies) {
		workers.emplace_back([&] {
			for (size_t index = next++; index < order.size(); index = next++) coverage.Run(order[index], tally);
		});
	}
	for (auto& worker: workers) worker.join();
	Tally total;
	for (auto& tally: tallies) total.Merge(tally);
	std::sort(total.lines.begin(), total.lines.end());
	for (const auto& line: total.lines) std::printf("%s\n", line.c_str());
	const auto prepared_states = total.states - total.states_refused;
	std::printf("prepare: %zu recipe rows, %zu programs, %zu static states (%zu refused), %zu programs prepared, "
	            "records %s\n",
	            programs.rows, total.programs, total.states, total.states_refused, total.programs_prepared,
	            use_records ? "used" : "ignored");
	std::printf("modules: %zu distinct for %zu prepared header states and %zu run-time static states, %.3f per run-time "
	            "state, max %zu; %zu from recorded recipes, %zu synthesized\n",
	            total.modules, prepared_states, total.runtime_states,
	            total.runtime_states ? static_cast<double>(total.modules) / static_cast<double>(total.runtime_states) : 0.0,
	            total.modules_max, total.modules_recorded, total.modules - total.modules_recorded);
	std::printf("modules per run-time state:");
	for (const auto& [count, states]: total.per_state) std::printf(" %zu:%zu", count, states);
	std::printf("\nextra modules beyond one per state: %zu dispatch modes, %zu descriptor modes, %zu resource shapes\n",
	            total.extra_modes, total.extra_descriptors, total.extra_shapes);
	std::printf("refused states:");
	for (const auto& [reason, count]: total.refusals) std::printf(" %s:%zu", reason.c_str(), count);
	std::printf("\ndry run: %zu prepared modules, %zu change under the build normalization, %zu refused\n", total.modules,
	            total.dry_run_changed, total.dry_run_refused);
	std::printf("coverage: %zu recorded compute recipes (%zu distinct runtime keys), %zu hits (%zu from recorded recipes, "
	            "%zu synthesized, %zu buffer lists served by the run-time buffer module), %zu distinct keys hit, %zu misses\n",
	            total.records, total.record_keys.size(), total.hits, total.hits_recorded, total.hits - total.hits_recorded,
	            total.hits_runtime_buffers, total.hit_keys.size(), total.records - total.hits);
	std::vector<std::pair<size_t, std::string>> ranked;
	for (const auto& [reason, count]: total.misses) ranked.emplace_back(count, reason);
	std::ranges::sort(ranked, std::greater {});
	for (const auto& [count, reason]: ranked) std::printf("miss %8zu %s\n", count, reason.c_str());
	std::printf("unused: %zu prepared modules match no recorded recipe (%zu from recorded recipes, %zu synthesized)\n",
	            total.unused, total.unused_recorded, total.unused - total.unused_recorded);
	return 0;
}

bool SelfTestPrepareCoverage() {
	IR::ConfigureRecompiler();
	constexpr uint64_t           Hash = 0x0123456789abcdefull;
	const std::vector<uint32_t>  caller {0xbe8c210cu, 0xbf810000u};
	const std::vector<uint32_t>  leaf_a {0x7e000280u, 0x7e020280u, 0xf0001f08u, 0x00000200u,
	                                     0xbf8c3f70u, 0xe0780000u, 0x80020200u, 0xbe80200cu};
	const std::vector<uint32_t>  leaf_b {0x7e000281u, 0x7e020280u, 0xf0001f08u, 0x00000200u,
	                                     0xbf8c3f70u, 0xe0780000u, 0x80020200u, 0xbe80200cu};
	const State                  state {64u, 1u, 1u, 786432u, 160u, 0u, 0u};
	const CodeStore              code {{Hash, caller}};
	Programs                     programs;
	programs.states[Hash] = {state};
	programs.rows         = 1;

	const auto make_record = [&](const std::vector<uint32_t>& fn) {
		IR::ResourceSpecialization spec;
		spec.buffers.resize(1u);
		spec.images.resize(1u);
		spec.images[0].dimension     = Recompiler::Decoder::ImageDimension::Dim2D;
		spec.images[0].numeric_class = Prospero::TextureNumericClass::Float;
		return ManifestModule {
		    .stage           = ShaderType::Compute,
		    .code_hash       = Hash,
		    .user_data_count = 16u,
		    .input           = ComputeHeaderInput(HeaderOf(state)),
		    .specialization  = std::move(spec),
		    .function_code   = fn,
		};
	};

	const std::unordered_map<uint64_t, std::vector<ManifestModule>> records {
	    {Hash, {make_record(leaf_a), make_record(leaf_b)}},
	};

	Tally t1;
	Coverage {.code = code, .programs = programs, .records = records, .functions = {}, .use_records = false, .list = false}
	    .Run(Hash, t1);
	if (t1.records != 2 || t1.hits != 0 || t1.misses["prepare-refused:calls:user-data-target"] != 2) {
		std::fprintf(stderr, "SelfTestPrepareCoverage check 1 failed: records=%zu hits=%zu refused=%zu\n", t1.records,
		             t1.hits, t1.misses["prepare-refused:calls:user-data-target"]);
		return false;
	}

	const std::array<std::span<const uint32_t>, 1> only_a {leaf_a};
	Tally t2;
	Coverage {.code = code, .programs = programs, .records = records, .functions = only_a, .use_records = false, .list = false}
	    .Run(Hash, t2);
	if (t2.records != 2 || t2.hits != 1 || t2.hits_recorded != 0 || t2.dry_run_changed != 0 ||
	    t2.dry_run_refused != 0 || t2.misses["calls:function-code"] != 1) {
		std::fprintf(stderr, "SelfTestPrepareCoverage check 2 failed: hits=%zu recorded=%zu changed=%zu refused=%zu miss=%zu\n",
		             t2.hits, t2.hits_recorded, t2.dry_run_changed, t2.dry_run_refused,
		             t2.misses["calls:function-code"]);
		return false;
	}

	const std::array<std::span<const uint32_t>, 2> both {leaf_a, leaf_b};
	Tally t3;
	Coverage {.code = code, .programs = programs, .records = records, .functions = both, .use_records = false, .list = false}
	    .Run(Hash, t3);
	if (t3.records != 2 || t3.hits != 2 || t3.hits_recorded != 0 || t3.modules != 2 || t3.dry_run_changed != 0 ||
	    t3.dry_run_refused != 0 || !t3.misses.empty()) {
		std::fprintf(stderr, "SelfTestPrepareCoverage check 3 failed: hits=%zu modules=%zu changed=%zu misses=%zu\n",
		             t3.hits, t3.modules, t3.dry_run_changed, t3.misses.size());
		return false;
	}

	Tally t4;
	Coverage {.code = code, .programs = programs, .records = records, .functions = only_a, .use_records = true, .list = false}
	    .Run(Hash, t4);
	if (t4.records != 2 || t4.hits != 1 || t4.hits_recorded != 1 || t4.hits_runtime_buffers != 0 ||
	    t4.misses["calls:function-code"] != 1) {
		std::fprintf(stderr, "SelfTestPrepareCoverage check 4 failed: hits=%zu recorded=%zu rb=%zu miss=%zu\n",
		             t4.hits, t4.hits_recorded, t4.hits_runtime_buffers, t4.misses["calls:function-code"]);
		return false;
	}

	return true;
}
