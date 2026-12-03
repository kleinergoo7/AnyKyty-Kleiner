#include "graphics/host_gpu/renderer/pipeline/pipelineManifest.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <xxhash.h>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;
namespace Decoder    = Recompiler::Decoder;

constexpr uint32_t CallThroughS2   = 0xbe822102u;
constexpr uint32_t CallThroughS4   = 0xbe842104u;
constexpr uint32_t ReturnThroughS2 = 0xbe802002u;
constexpr uint32_t ReturnThroughS4 = 0xbe802004u;
constexpr uint32_t MoveOneToS10    = 0xbe8a0381u;
constexpr uint32_t MoveTwoToS10    = 0xbe8a0382u;
constexpr uint32_t MoveTwoToS11    = 0xbe8b0382u;
constexpr uint32_t MoveS6ToS2      = 0xbe820306u;
constexpr uint32_t MoveS7ToS3      = 0xbe830307u;
constexpr uint32_t EndProgram      = 0xbf810000u;

constexpr uint64_t FirstLeaf  = 0x200900000ull;
constexpr uint64_t SecondLeaf = 0x200900100ull;

const std::vector<uint32_t> Caller {CallThroughS2, CallThroughS4, EndProgram};
const std::vector<uint32_t> FirstCode {MoveOneToS10, ReturnThroughS2};
const std::vector<uint32_t> SecondCode {MoveTwoToS11, MoveOneToS10, ReturnThroughS4};

int g_failures = 0;

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "FAILED: %s\n", what.c_str());
	g_failures++;
}

using Memory = std::map<uint64_t, std::vector<uint32_t>>;

bool ReadMemory(void* userdata, uint64_t address, std::span<uint32_t> words) {
	const auto& memory = *static_cast<const Memory*>(userdata);
	for (const auto& [base, code]: memory) {
		const uint64_t end = base + code.size() * sizeof(uint32_t);
		if (address < base || address >= end || (address - base) % sizeof(uint32_t) != 0) continue;
		const auto first = (address - base) / sizeof(uint32_t);
		for (size_t i = 0; i < words.size(); i++) {
			words[i] = first + i < code.size() ? code[first + i] : 0u;
		}
		return true;
	}
	return false;
}

struct Stage {
	ShaderComputeInputInfo     info {};
	std::vector<uint32_t>      user_data;
	Recompiler::CompileOptions options;

	Stage(): user_data(8, 0u) {
		info.wave_size          = 64;
		info.host_subgroup_size = 64;
		info.threads_num[0]     = 64;
		info.threads_num[1]     = 1;
		info.threads_num[2]     = 1;
		info.thread_ids_num     = 1;
		options.stage              = ShaderType::Compute;
		options.wave_size          = 64;
		options.shader_hash        = XXH3_64bits(Caller.data(), Caller.size() * sizeof(uint32_t));
		options.dump_ir            = false;
		options.user_data          = user_data;
		options.input_info.compute = &info;
	}
};

std::array<uint32_t, 8> Targets(uint64_t first, uint64_t second) {
	return {0u, 0u, static_cast<uint32_t>(first), static_cast<uint32_t>(first >> 32u),
	        static_cast<uint32_t>(second), static_cast<uint32_t>(second >> 32u), 0u, 0u};
}

std::vector<uint32_t> FunctionCode(const Recompiler::ShaderSource& source) {
	const auto linked = std::span<const uint32_t>(source.linked->code).subspan(source.code.size());
	return {linked.begin(), linked.end()};
}

bool SameProgram(const Recompiler::ShaderSource& left, const Recompiler::ShaderSource& right) {
	if (!left.linked || !right.linked || left.linked->code != right.linked->code ||
	    left.linked->functions.size() != right.linked->functions.size() ||
	    left.linked->observed_function.size() != right.linked->observed_function.size() ||
	    left.linked->decoded.instructions.size() != right.linked->decoded.instructions.size()) return false;
	for (size_t i = 0; i < left.linked->functions.size(); i++) {
		if (left.linked->functions[i].offset != right.linked->functions[i].offset ||
		    left.linked->functions[i].size != right.linked->functions[i].size) return false;
	}
	for (size_t i = 0; i < left.linked->decoded.instructions.size(); i++) {
		const auto& a = left.linked->decoded.instructions[i];
		const auto& b = right.linked->decoded.instructions[i];
		if (a.opcode != b.opcode || a.pc != b.pc || a.branch_target != b.branch_target ||
		    a.word_count != b.word_count || !std::equal(a.raw, a.raw + a.word_count, b.raw)) return false;
	}
	return true;
}

std::vector<uint32_t> Compile(const Stage& stage, const Recompiler::ShaderSource& source,
                              const std::array<uint32_t, 8>& user_data) {
	auto                       translated = Recompiler::TranslateProgram(source.linked->decoded, stage.options);
	const auto                 plan       = IR::ExtractResourcePlan(translated.program);
	const IR::SrtRuntime       runtime {.user_data = user_data};
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization specialization;
	if (!IR::MaterializeResources(plan, runtime, snapshot, specialization)) return {};
	return Recompiler::CompileProgram(std::move(translated), stage.options, specialization, 0u).spirv;
}

std::vector<ManifestModule> Reload(const std::vector<ManifestModule>& recipes, std::string& text) {
	PipelineManifest written;
	written.modules  = recipes;
	const auto bytes = SaveManifest(written);
	text.assign(bytes.begin(), bytes.end());
	PipelineManifest loaded;
	uint32_t         skipped = 0;
	Check(LoadManifest(bytes, loaded, &skipped) && skipped == 0, "the manifest reads back");
	return loaded.modules;
}

uint32_t Unreadable(std::string text) {
	PipelineManifest loaded;
	uint32_t         skipped = 0;
	const std::vector<uint8_t> bytes(text.begin(), text.end());
	LoadManifest(bytes, loaded, &skipped);
	return skipped + (loaded.modules.empty() ? 0u : 1000u);
}

void LinkedFromTheGame() {
	Stage  stage;
	Memory memory {{FirstLeaf, FirstCode}, {SecondLeaf, SecondCode}};
	const auto user_data = Targets(FirstLeaf, SecondLeaf);
	const IR::SrtRuntime runtime {.user_data = user_data, .userdata = &memory, .read_specialization_memory = ReadMemory};

	auto live = Recompiler::PrepareShaderSource(Caller, stage.options);
	Check(live.calls.size() == 2 && !live.expand_calls && live.unsupported_call_pc == UINT32_MAX,
	      "the caller has two plain call sites");
	Recompiler::RefreshShaderSource(live, runtime);
	Check(live.linked.has_value() && live.revision == 1, "the game links the two leaves");
	const auto functions = FunctionCode(live);
	std::vector<uint32_t> expected = FirstCode;
	expected.insert(expected.end(), SecondCode.begin(), SecondCode.end());
	Check(functions == expected, "the function code is the leaves in call order");

	ManifestModule recipe {.stage = ShaderType::Compute, .code_hash = stage.options.shader_hash, .user_data_count = 8,
	                       .function_code = functions};
	recipe.input = stage.info;
	NormalizeManifestInput(recipe);
	auto plain = recipe;
	plain.function_code.clear();
	auto other = recipe;
	other.function_code.front() = MoveTwoToS10;
	Check(ManifestModuleIdentity(recipe, {}) != ManifestModuleIdentity(plain, {}) &&
	      ManifestModuleIdentity(recipe, {}) != ManifestModuleIdentity(other, {}),
	      "the function code is part of the recipe identity");

	std::string text;
	const auto  loaded = Reload({recipe, other}, text);
	Check(text.find(" fn=be8a0381be802002be8b0382be8a0381be802004") != std::string::npos,
	      "the manifest line carries the function code");
	Check(loaded.size() == 2 && std::ranges::any_of(loaded, [&](const ManifestModule& module) {
		      return module.function_code == functions;
	      }) && std::ranges::any_of(loaded, [&](const ManifestModule& module) {
		      return module.function_code == other.function_code;
	      }), "both recipes read back with their function code");

	const auto line_end = text.find('\n', text.find("\nM ") + 1);
	const auto line     = text.substr(0, line_end + 1);
	const auto fn       = line.find(" fn=");
	Check(fn != std::string::npos && Unreadable(line) == 1000u, "one recipe line reads alone");
	auto odd = line;
	odd.insert(fn + 4, "1");
	Check(Unreadable(odd) == 1u, "a function code that is not whole words is refused");
	auto pixel = line;
	pixel.replace(pixel.find(" cs "), 4, " ps ");
	Check(Unreadable(pixel) == 1u, "a function code on a graphics stage is refused");

	auto prepared = Recompiler::PrepareShaderSource(Caller, stage.options);
	Check(Recompiler::LinkShaderSource(prepared, loaded.front().function_code == functions
	                                                 ? loaded.front().function_code : loaded.back().function_code),
	      "the recipe links at startup");
	Check(SameProgram(prepared, live), "the program linked from the recipe is the one the game linked");
	const auto from_recipe = Compile(stage, prepared, user_data);
	Check(!from_recipe.empty() && from_recipe == Compile(stage, live, user_data),
	      "both compile to the same SPIR-V");

	const auto revision = prepared.revision;
	Recompiler::RefreshShaderSource(prepared, runtime);
	Check(prepared.revision == revision && SameProgram(prepared, live),
	      "the game keeps the prepared program when its leaves are unchanged");
	Check(prepared.reads.size() == 2 && prepared.reads[0].first == FirstLeaf && prepared.reads[1].first == SecondLeaf,
	      "the game still watches both leaves");

	memory[FirstLeaf].front() = MoveTwoToS10;
	Recompiler::RefreshShaderSource(prepared, runtime);
	Check(prepared.revision == revision + 1 && FunctionCode(prepared) == other.function_code,
	      "the game relinks when a leaf changed");
}

void RefusedRecipes() {
	Stage stage;
	std::vector<uint32_t> functions = FirstCode;
	functions.insert(functions.end(), SecondCode.begin(), SecondCode.end());
	const auto refused = [&](std::vector<uint32_t> code, const char* what) {
		auto source = Recompiler::PrepareShaderSource(Caller, stage.options);
		Check(!Recompiler::LinkShaderSource(source, code) && !source.linked.has_value() && source.revision == 0, what);
	};
	auto shorter = functions;
	shorter.pop_back();
	refused(shorter, "a function code that ends inside a leaf is refused");
	auto longer = functions;
	longer.push_back(MoveOneToS10);
	refused(longer, "a function code with words left over is refused");
	refused(FirstCode, "a function code with one leaf for two call sites is refused");
	auto swapped = SecondCode;
	swapped.insert(swapped.end(), FirstCode.begin(), FirstCode.end());
	refused(swapped, "a leaf that returns through another register is refused");
	refused({EndProgram, ReturnThroughS2, MoveOneToS10, ReturnThroughS4}, "a leaf that ends the program is refused");
	refused({}, "an empty function code is refused");

	const std::vector<uint32_t> plain {MoveOneToS10, EndProgram};
	auto source = Recompiler::PrepareShaderSource(plain, stage.options);
	Check(source.calls.empty() && !Recompiler::LinkShaderSource(source, functions),
	      "a program without calls takes no function code");
}

void SharedLeaf() {
	Stage  stage;
	Memory memory {{FirstLeaf, FirstCode}};
	const std::vector<uint32_t> twice {CallThroughS2, MoveS6ToS2, MoveS7ToS3, CallThroughS2, EndProgram};
	stage.options.shader_hash = XXH3_64bits(twice.data(), twice.size() * sizeof(uint32_t));
	const std::array<uint32_t, 8> user_data {0u, 0u, static_cast<uint32_t>(FirstLeaf), static_cast<uint32_t>(FirstLeaf >> 32u),
	                                         0u, 0u, static_cast<uint32_t>(FirstLeaf), static_cast<uint32_t>(FirstLeaf >> 32u)};
	const IR::SrtRuntime runtime {.user_data = user_data, .userdata = &memory, .read_specialization_memory = ReadMemory};
	auto live = Recompiler::PrepareShaderSource(twice, stage.options);
	Check(live.calls.size() == 2 && !live.expand_calls, "the caller calls twice through one register pair");
	Recompiler::RefreshShaderSource(live, runtime);
	const auto functions = FunctionCode(live);
	Check(functions == std::vector<uint32_t> {MoveOneToS10, ReturnThroughS2, MoveOneToS10, ReturnThroughS2},
	      "two calls of one leaf record it twice");
	auto prepared = Recompiler::PrepareShaderSource(twice, stage.options);
	Check(Recompiler::LinkShaderSource(prepared, functions) && SameProgram(prepared, live),
	      "the recipe of a leaf called twice links like the game");
	const auto revision = prepared.revision;
	Recompiler::RefreshShaderSource(prepared, runtime);
	Check(prepared.revision == revision && prepared.reads.size() == 1,
	      "the game keeps the prepared program and reads the shared leaf once");
}

void LinkedImageRecipeNormalization() {
	IR::ConfigureRecompiler();
	constexpr uint32_t CallThroughS12   = 0xbe8c210cu;
	constexpr uint32_t ReturnThroughS12 = 0xbe80200cu;
	constexpr uint64_t ImageLeaf        = 0x200900200ull;
	constexpr uint64_t TextureAddr      = 0x200a00000ull;
	constexpr uint64_t OutputAddr       = 0x200b00000ull;
	constexpr uint32_t Format8888       = 56u;
	constexpr uint32_t Format32UInt     = 20u;

	const std::vector<uint32_t> caller {CallThroughS12, EndProgram};
	const std::vector<uint32_t> leaf {0x7e000280u, 0x7e020280u, 0xf0001f08u, 0x00000200u,
	                                  0xbf8c3f70u, 0xe0780000u, 0x80020200u, ReturnThroughS12};
	Memory memory {{ImageLeaf, leaf}};

	const auto               base = TextureAddr >> 8u;
	std::array<uint32_t, 16> user_data {
	    static_cast<uint32_t>(base),
	    static_cast<uint32_t>((base >> 32u) & 0xffu) | (Format8888 << 20u) | (3u << 30u),
	    15u,
	    0xfacu | (9u << 28u),
	    0u,
	    0u,
	    0u,
	    0u,
	    static_cast<uint32_t>(OutputAddr),
	    static_cast<uint32_t>(OutputAddr >> 32u),
	    64u,
	    0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u),
	    static_cast<uint32_t>(ImageLeaf),
	    static_cast<uint32_t>(ImageLeaf >> 32u),
	    0u,
	    0u,
	};

	ShaderComputeInputInfo info {};
	info.wave_size          = 64;
	info.host_subgroup_size = 32;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	info.workgroup_register = 16;
	info.group_id[0]        = true;

	Recompiler::CompileOptions options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = info.wave_size;
	options.shader_hash        = XXH3_64bits(caller.data(), caller.size() * sizeof(uint32_t));
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &info;

	const IR::SrtRuntime source_runtime {.user_data = user_data, .userdata = &memory, .read_specialization_memory = ReadMemory};
	auto live = Recompiler::PrepareShaderSource(caller, options);
	Check(live.calls.size() == 1 && !live.expand_calls, "linked image caller has one user-data call");
	Recompiler::RefreshShaderSource(live, source_runtime);
	Check(live.linked.has_value() && live.call_words.empty() && FunctionCode(live) == leaf,
	      "linked image caller links its leaf cleanly");
	if (!live.linked.has_value()) return;

	auto       translated = Recompiler::TranslateProgram(live.linked->decoded, options);
	const auto plan       = IR::ExtractResourcePlan(translated.program);
	Check(plan.info.images.size() == 1u && plan.info.buffers.size() == 1u,
	      "linked image caller extracts one image and one buffer");

	const IR::SrtRuntime       runtime {.user_data                        = user_data,
	                                    .userdata                         = &memory,
	                                    .read_specialization_memory       = ReadMemory,
	                                    .runtime_stride                   = true,
	                                    .runtime_compute_buffer_addresses = true};
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization live_spec;
	Check(IR::MaterializeResources(plan, runtime, snapshot, live_spec),
	      "linked image caller materializes at run time");
	Check(!live_spec.images.empty() && live_spec.images[0].heap &&
	          live_spec.images[0].indirect_mapping_offset == plan.srt_reads.size(),
	      "linked image caller places heap image at srt_reads.size() at run time");

	const auto synthesized = SynthesizeComputeVariants(info, translated.program, plan, {});
	Check(synthesized.size() == 1u && !synthesized[0].specialization.images.empty() &&
	          synthesized[0].specialization.images[0].heap,
	      "synthesized compute variant normalizes linked image onto heap");

	IR::ResourceSpecialization direct_shape;
	direct_shape.buffers.resize(1u);
	direct_shape.images.resize(1u);
	direct_shape.images[0].dimension     = Decoder::ImageDimension::Dim2D;
	direct_shape.images[0].numeric_class = Prospero::TextureNumericClass::Float;
	ManifestModule record {
	    .stage           = ShaderType::Compute,
	    .code_hash       = options.shader_hash,
	    .user_data_count = 16u,
	    .input           = info,
	    .specialization  = direct_shape,
	    .function_code   = FunctionCode(live),
	};
	std::string                refusal;
	IR::ResourceSpecialization resolved = record.specialization;
	Check(ResolveManifestSpecialization(record, translated.program, plan, resolved, refusal),
	      "linked image manifest record resolves specialization: " + refusal);
	FinishManifestSpecialization(record, plan, true, resolved);
	Check(!resolved.images.empty() && resolved.images[0].heap &&
	          resolved.images[0].indirect_mapping_offset == plan.srt_reads.size(),
	      "normalized linked image manifest record uses heap offset srt_reads.size()");

	auto padded_live = live_spec;
	IR::PadComputeSelections(plan, padded_live);
	IR::ShareNullBufferVariants(plan, padded_live, true);
	if (!synthesized.empty()) {
		auto synth_spec = synthesized[0].specialization;
		IR::ShareNullBufferVariants(plan, synth_spec, true);
		Check(resolved == synth_spec,
		      "normalized linked image manifest record matches synthesized variant");
	}
	Check(resolved == padded_live,
	      "normalized linked image manifest record matches run-time specialization");
	Check(resolved.images == live_spec.images,
	      "normalized linked image views match run-time heap arms");

	std::string prepare_refusal;
	const auto  prepared_source = PrepareManifestShader(record, caller, options, prepare_refusal);
	Check(prepared_source.has_value() && prepared_source->linked.has_value() &&
	          SameProgram(*prepared_source, live),
	      "PrepareManifestShader links the recorded function code identically");
}

}

int main() {
	LinkedFromTheGame();
	RefusedRecipes();
	SharedLeaf();
	LinkedImageRecipeNormalization();
	if (g_failures != 0) {
		std::fprintf(stderr, "kyty_shim_call_program_recipes: %d failed\n", g_failures);
		return 1;
	}
	std::printf("kyty_shim_call_program_recipes: ok\n");
	return 0;
}
