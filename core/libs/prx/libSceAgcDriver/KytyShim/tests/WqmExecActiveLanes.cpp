#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"
#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInstructions.h"
#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInternal.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <spirv-tools/libspirv.hpp>

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

namespace IR    = Libs::Graphics::ShaderRecompiler::IR;
namespace Spirv = Libs::Graphics::ShaderRecompiler::Spirv;
namespace Emit  = Spirv::Emitter;

constexpr const char* Name = "kyty_shim_wqm_exec_active_lanes";

int g_failures = 0;

void Check(bool ok, const std::string& what) {
	if (ok) return;
	if (g_failures++ < 16) {
		std::fprintf(stderr, "%s: FAILED: %s\n", Name, what.c_str());
	}
}

enum class Lane : uint8_t { Absent, Live, Helper };

using Word4 = std::array<uint32_t, 4>;
using Lanes = std::vector<Lane>;

struct Shader {
	std::vector<uint32_t> words;
	uint32_t              wave_size = 32;
	uint32_t              helper    = 0;
	uint32_t              input_lo  = 0;
	uint32_t              input_hi  = 0;
	uint32_t              wqm       = 0;
	bool                  is_pixel  = true;
};

void ValidateModule(const std::vector<uint32_t>& words, const std::string& label) {
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
		messages += message;
		messages += '\n';
	});
	if (!tools.Validate(words)) {
		std::string text;
		tools.Disassemble(words, &text, SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES);
		Check(false, label + ": SPIR-V validation failed:\n" + messages + text);
	}
}

Shader BuildDirectModule(Libs::Graphics::ShaderType stage, uint32_t wave_size) {
	IR::Program program;
	program.stage     = stage;
	program.wave_size = wave_size;
	const Libs::Graphics::ShaderPixelInputInfo   pixel {};
	const Libs::Graphics::ShaderComputeInputInfo compute {};
	Libs::Graphics::ShaderStageInputInfo         input_info {};
	if (stage == Libs::Graphics::ShaderType::Pixel) {
		input_info.pixel = &pixel;
	} else {
		input_info.compute = &compute;
	}
	const Spirv::Profile profile {};
	Emit::EmitterState   state(program, input_info, profile);
	auto&                builder = state.builder;
	builder.RequireCapability(spv::CapabilityShader);
	builder.RequireCapability(spv::CapabilityInt64);
	builder.RequireCapability(spv::CapabilityGroupNonUniform);
	builder.RequireCapability(spv::CapabilityGroupNonUniformBallot);
	const auto u32     = Emit::TypeU32(state);
	const auto boolean = Emit::TypeBool(state);
	Shader     shader;
	shader.wave_size = wave_size;
	shader.is_pixel  = stage == Libs::Graphics::ShaderType::Pixel;
	if (shader.is_pixel) {
		shader.helper = Emit::DefineInterfaceVariable(state, boolean, spv::StorageClassInput, "gl_HelperInvocation");
		builder.AddAnnotation(spv::OpDecorate, shader.helper, spv::DecorationBuiltIn, spv::BuiltInHelperInvocation);
		state.helper_invocation_variable = shader.helper;
	} else {
		shader.input_lo = Emit::DefineInterfaceVariable(state, u32, spv::StorageClassInput, "input_lo");
		builder.AddAnnotation(spv::OpDecorate, shader.input_lo, spv::DecorationLocation, 0u);
		shader.input_hi = Emit::DefineInterfaceVariable(state, u32, spv::StorageClassInput, "input_hi");
		builder.AddAnnotation(spv::OpDecorate, shader.input_hi, spv::DecorationLocation, 1u);
	}
	state.main_func   = builder.AllocateId();
	state.entry_label = builder.AllocateId();
	builder.AddFunction(spv::OpFunction, Emit::TypeVoid(state), state.main_func, spv::FunctionControlMaskNone,
	                    Emit::TypeFunction(state));
	Emit::EmitLabel(state, state.entry_label);
	uint32_t source_lo = 0;
	uint32_t source_hi = Emit::ConstantU32(state, 0);
	if (shader.is_pixel) {
		const auto live_mask = Emit::EmitLiveMask(state);
		source_lo            = builder.AllocateId();
		builder.AddFunction(spv::OpCompositeExtract, u32, source_lo, live_mask, 0);
		if (wave_size == 64u) {
			source_hi = builder.AllocateId();
			builder.AddFunction(spv::OpCompositeExtract, u32, source_hi, live_mask, 1);
		}
	} else {
		source_lo = builder.AllocateId();
		builder.AddFunction(spv::OpLoad, u32, source_lo, shader.input_lo);
		source_hi = builder.AllocateId();
		builder.AddFunction(spv::OpLoad, u32, source_hi, shader.input_hi);
	}
	const auto source_u64 = Emit::PackU64(state, source_lo, source_hi);
	shader.wqm            = Emit::EmitWqmU64(state, source_u64);
	builder.AddFunction(spv::OpReturn);
	builder.AddFunction(spv::OpFunctionEnd);
	builder.AddMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
	const auto model = stage == Libs::Graphics::ShaderType::Pixel ? spv::ExecutionModelFragment
	                                                              : spv::ExecutionModelGLCompute;
	builder.AddEntryPoint(model, state.main_func, "main", state.interface_variables);
	if (stage == Libs::Graphics::ShaderType::Pixel) {
		builder.AddExecutionMode(state.main_func, spv::ExecutionModeOriginUpperLeft);
	} else {
		builder.AddExecutionMode(state.main_func, spv::ExecutionModeLocalSize, wave_size, 1u, 1u);
	}
	shader.words = builder.Build();
	ValidateModule(shader.words, (shader.is_pixel ? "fragment wave" : "compute wave") + std::to_string(wave_size));
	return shader;
}

uint64_t AsU64(const Word4& v) {
	return static_cast<uint64_t>(v[0]) | (static_cast<uint64_t>(v[1]) << 32u);
}

Word4 FromU64(uint64_t v) {
	return {static_cast<uint32_t>(v), static_cast<uint32_t>(v >> 32u), 0u, 0u};
}

std::string Hex64(uint64_t value) {
	char buf[24];
	std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(value));
	return buf;
}

struct ExecResult {
	std::map<uint32_t, std::vector<Word4>> values;
	std::string                            error;
	uint32_t                               ballot_count = 0;

	[[nodiscard]] uint64_t U64At(uint32_t id, size_t lane) const {
		const auto found = values.find(id);
		return found == values.end() ? 0 : AsU64(found->second[lane]);
	}
};

ExecResult Run(const Shader& shader, const Lanes& lanes, uint64_t input_mask, bool ballot_includes_helpers = true) {
	ExecResult                 result;
	std::map<uint32_t, Word4>  constants;
	std::set<uint32_t>         u64_types;
	std::set<uint32_t>         vec4_types;
	const auto&                words  = shader.words;
	const auto                 count  = lanes.size();
	const auto                 active = [&](size_t lane) { return lane < count && lanes[lane] != Lane::Absent; };
	bool                       inside = false;
	const auto get = [&](uint32_t id, size_t lane) -> Word4 {
		if (const auto found = constants.find(id); found != constants.end()) return found->second;
		if (const auto found = result.values.find(id); found != result.values.end()) return found->second[lane];
		result.error = "module reads id " + std::to_string(id) + " before defining it";
		return {};
	};
	for (size_t at = 5; at < words.size() && result.error.empty();) {
		const auto length = words[at] >> 16u;
		const auto op     = static_cast<spv::Op>(words[at] & 0xffffu);
		if (length == 0) {
			result.error = "zero-length instruction";
			break;
		}
		const auto operand = [&](uint32_t index) { return words[at + index]; };
		if (op == spv::OpTypeInt && length >= 4 && operand(2) == 64u) {
			u64_types.insert(operand(1));
		} else if (op == spv::OpTypeVector && length >= 4 && operand(3) == 4u) {
			vec4_types.insert(operand(1));
		} else if (op == spv::OpConstant) {
			const uint32_t hi = length >= 5 ? operand(4) : 0u;
			constants[operand(2)] = {operand(3), hi, 0u, 0u};
		} else if (op == spv::OpConstantTrue) {
			constants[operand(2)] = {1u, 0u, 0u, 0u};
		} else if (op == spv::OpConstantFalse) {
			constants[operand(2)] = {0u, 0u, 0u, 0u};
		} else if (op == spv::OpConstantComposite) {
			Word4 value {};
			for (uint32_t index = 3; index < length && index < 7; index++) value[index - 3] = constants[operand(index)][0];
			constants[operand(2)] = value;
		}
		if (op == spv::OpLabel) inside = true;
		if (!inside || op == spv::OpLabel) {
			at += length;
			continue;
		}
		if (op == spv::OpReturn || op == spv::OpFunctionEnd) break;
		const auto         type_id = operand(1);
		const auto         id      = operand(2);
		const bool         is_u64  = u64_types.contains(type_id);
		const bool         is_vec4 = vec4_types.contains(type_id);
		std::vector<Word4> out(count, Word4 {0xbad0bad0u, 0xbad0bad0u, 0u, 0u});
		if (op == spv::OpGroupNonUniformBallot) {
			++result.ballot_count;
			Word4 mask {};
			for (size_t lane = 0; lane < count; lane++) {
				const bool participates =
				    ballot_includes_helpers ? active(lane) : (lane < count && lanes[lane] == Lane::Live);
				if (participates && get(operand(4), lane)[0] != 0) mask[lane / 32] |= 1u << (lane % 32);
			}
			for (size_t lane = 0; lane < count; lane++) {
				if (active(lane)) out[lane] = mask;
			}
		} else if (op == spv::OpGroupNonUniformQuadBroadcast) {
			const uint32_t quad_lane = get(operand(5), 0)[0] & 3u;
			for (size_t lane = 0; lane < count && result.error.empty(); lane++) {
				if (!active(lane)) continue;
				const size_t source = (lane & ~size_t {3}) | quad_lane;
				out[lane]           = active(source) ? get(operand(4), source) : Word4 {};
			}
		} else {
			for (size_t lane = 0; lane < count && result.error.empty(); lane++) {
				if (!active(lane)) continue;
				const bool plain = op != spv::OpLoad && op != spv::OpCompositeConstruct && op != spv::OpSelect;
				const auto a     = plain && length > 3 ? get(operand(3), lane) : Word4 {};
				const auto b     = plain && op != spv::OpCompositeExtract && length > 4 ? get(operand(4), lane) : Word4 {};
				if (is_u64 && (op == spv::OpShiftRightLogical || op == spv::OpShiftLeftLogical || op == spv::OpBitwiseOr ||
				               op == spv::OpBitwiseAnd || op == spv::OpIMul)) {
					const uint64_t av = AsU64(a);
					const uint64_t bv = AsU64(b);
					uint64_t       rv = 0;
					switch (op) {
						case spv::OpShiftRightLogical: rv = b[0] >= 64u ? 0 : (av >> b[0]); break;
						case spv::OpShiftLeftLogical: rv = b[0] >= 64u ? 0 : (av << b[0]); break;
						case spv::OpBitwiseOr: rv = av | bv; break;
						case spv::OpBitwiseAnd: rv = av & bv; break;
						case spv::OpIMul: rv = av * bv; break;
						default: break;
					}
					out[lane] = FromU64(rv);
					continue;
				}
				if (is_vec4 && (op == spv::OpShiftRightLogical || op == spv::OpShiftLeftLogical || op == spv::OpBitwiseOr ||
				                op == spv::OpBitwiseAnd)) {
					Word4 rv {};
					for (uint32_t c = 0; c < 4; c++) {
						switch (op) {
							case spv::OpShiftRightLogical: rv[c] = b[c] >= 32u ? 0u : (a[c] >> b[c]); break;
							case spv::OpShiftLeftLogical: rv[c] = b[c] >= 32u ? 0u : (a[c] << b[c]); break;
							case spv::OpBitwiseOr: rv[c] = a[c] | b[c]; break;
							case spv::OpBitwiseAnd: rv[c] = a[c] & b[c]; break;
							default: break;
						}
					}
					out[lane] = rv;
					continue;
				}
				Word4 r {};
				switch (op) {
					case spv::OpLoad:
						r[0] = operand(3) == shader.helper     ? (lanes[lane] == Lane::Helper ? 1u : 0u)
						       : operand(3) == shader.input_lo ? static_cast<uint32_t>(input_mask)
						       : operand(3) == shader.input_hi ? static_cast<uint32_t>(input_mask >> 32u)
						                                       : 0u;
						break;
					case spv::OpLogicalNot: r[0] = a[0] == 0 ? 1u : 0u; break;
					case spv::OpLogicalAnd: r[0] = (a[0] != 0 && b[0] != 0) ? 1u : 0u; break;
					case spv::OpINotEqual: r[0] = a[0] != b[0] ? 1u : 0u; break;
					case spv::OpSelect:
						r = get(operand(3), lane)[0] != 0 ? get(operand(4), lane) : get(operand(5), lane);
						break;
					case spv::OpBitcast: r = a; break;
					case spv::OpCompositeExtract: r[0] = a[operand(4) & 3u]; break;
					case spv::OpCompositeConstruct:
						for (uint32_t c = 0; c < 4 && 3 + c < length; c++) {
							r[c] = get(operand(3 + c), lane)[0];
						}
						break;
					case spv::OpUConvert: r[0] = a[0]; break;
					case spv::OpShiftRightLogical: r[0] = b[0] >= 32u ? 0u : (a[0] >> b[0]); break;
					case spv::OpShiftLeftLogical: r[0] = b[0] >= 32u ? 0u : (a[0] << b[0]); break;
					case spv::OpBitwiseAnd: r[0] = a[0] & b[0]; break;
					case spv::OpBitwiseOr: r[0] = a[0] | b[0]; break;
					default: result.error = "opcode " + std::to_string(static_cast<uint32_t>(op)) + " is not modelled"; break;
				}
				out[lane] = r;
			}
		}
		result.values[id] = std::move(out);
		at += length;
	}
	return result;
}

uint64_t ReferenceWqm(uint64_t mask) {
	uint64_t merged = mask | (mask >> 1u);
	merged |= merged >> 2u;
	return (merged & 0x1111111111111111ull) * 15ull;
}

Lanes PartialQuadLayout(uint32_t wave_size) {
	constexpr std::array<std::array<Lane, 4>, 8> Quads {{
	    {Lane::Live, Lane::Live, Lane::Live, Lane::Live},
	    {Lane::Absent, Lane::Live, Lane::Helper, Lane::Absent},
	    {Lane::Absent, Lane::Absent, Lane::Live, Lane::Helper},
	    {Lane::Helper, Lane::Live, Lane::Helper, Lane::Absent},
	    {Lane::Helper, Lane::Helper, Lane::Helper, Lane::Helper},
	    {Lane::Live, Lane::Absent, Lane::Helper, Lane::Absent},
	    {Lane::Absent, Lane::Helper, Lane::Live, Lane::Absent},
	    {Lane::Absent, Lane::Absent, Lane::Absent, Lane::Absent},
	}};
	Lanes lanes;
	for (uint32_t lane = 0; lane < wave_size; lane++) lanes.push_back(Quads[(lane / 4) % Quads.size()][lane % 4]);
	if (wave_size == 64u) lanes[32] = Lane::Absent;
	return lanes;
}

void CheckPixelActiveIntersection(const Shader& shader, const Lanes& lanes, const std::string& label,
                                  bool ballot_includes_helpers) {
	const auto run = Run(shader, lanes, 0, ballot_includes_helpers);
	Check(run.error.empty(), label + ": " + run.error);
	if (!run.error.empty()) return;

	uint64_t live_mask   = 0;
	uint64_t active_mask = 0;
	for (size_t lane = 0; lane < lanes.size(); lane++) {
		if (lanes[lane] != Lane::Absent) active_mask |= uint64_t {1} << lane;
		if (lanes[lane] == Lane::Live) live_mask |= uint64_t {1} << lane;
	}
	uint64_t expected_wqm = ReferenceWqm(live_mask) & active_mask;
	for (size_t quad = 0; quad < lanes.size(); quad += 4) {
		bool quad_live = false;
		for (size_t k = 0; k < 4; k++) {
			quad_live |= lanes[quad + k] == Lane::Live;
		}
		if (quad_live) {
			for (size_t k = 0; k < 4; k++) {
				if (lanes[quad + k] != Lane::Absent) {
					Check((expected_wqm & (uint64_t {1} << (quad + k))) != 0,
					      label + ": launched helper/live lane in live quad must remain in expected WQM");
				}
			}
		}
	}

	for (size_t lane = 0; lane < lanes.size(); lane++) {
		if (lanes[lane] == Lane::Absent) continue;
		const uint64_t got = run.U64At(shader.wqm, lane);
		Check(got == expected_wqm,
		      label + ": lane " + std::to_string(lane) + " wqm=" + Hex64(got) + ", expected=" + Hex64(expected_wqm));
		Check((got & ~active_mask) == 0, label + ": WQM retained absent host lanes");
		break;
	}

	uint64_t e         = 0;
	size_t   first_act = lanes.size();
	for (size_t lane = 0; lane < lanes.size(); lane++) {
		if (lanes[lane] != Lane::Absent) {
			first_act = lane;
			e         = run.U64At(shader.wqm, lane);
			break;
		}
	}
	Check(first_act < lanes.size(), label + ": layout must have active lanes");
	std::vector<uint32_t> keys(lanes.size());
	for (size_t lane = 0; lane < lanes.size(); lane++) keys[lane] = static_cast<uint32_t>(lane % 13u);

	uint32_t       passes = 0;
	const uint32_t cap    = 256u;
	while (e != 0 && passes < cap) {
		++passes;
		const uint32_t first_lane = static_cast<uint32_t>(std::countr_zero(e));
		if (lanes[first_lane] == Lane::Absent) {
			break;
		}
		const uint32_t chosen_key = keys[first_lane];
		uint64_t       matched    = 0;
		for (size_t lane = 0; lane < lanes.size(); lane++) {
			if (lanes[lane] != Lane::Absent && keys[lane] == chosen_key) matched |= uint64_t {1} << lane;
		}
		e &= ~matched;
	}
	Check(e == 0 && passes <= shader.wave_size,
	      label + ": waterfall loop failed to drain exec copy (remaining=" + Hex64(e) +
	          ", passes=" + std::to_string(passes) + ")");
}

void CheckComputeUnchanged(uint32_t wave_size) {
	const auto shader = BuildDirectModule(Libs::Graphics::ShaderType::Compute, wave_size);
	Lanes      lanes(wave_size, Lane::Live);
	lanes[1] = Lane::Absent;
	lanes[2] = Lane::Absent;
	const uint64_t raw_input = wave_size == 64u ? 0x0001000000000011ull : 0x00000101ull;
	const auto     run       = Run(shader, lanes, raw_input);
	Check(run.error.empty(), "compute wave" + std::to_string(wave_size) + ": " + run.error);
	Check(run.ballot_count == 0, "compute WqmU64 emitted OpGroupNonUniformBallot");
	const uint64_t expected = ReferenceWqm(raw_input);
	const uint64_t got      = run.U64At(shader.wqm, 0);
	Check(got == expected, "compute WqmU64 altered quad expansion");
}

void CheckEmitProgramPixelCapabilities() {
	IR::Program program;
	program.stage                      = Libs::Graphics::ShaderType::Pixel;
	program.wave_size                  = 32;
	program.srt_plan_complete          = true;
	program.resource_tracking_complete = true;
	program.shader_info_complete       = true;
	program.block_storage.push_back(std::make_unique<IR::Block>());
	auto* block = program.block_storage.back().get();
	block->id   = 0;
	program.blocks.push_back(block);
	block->terminator.kind = Libs::Graphics::ShaderRecompiler::CFG::TerminatorKind::Return;
	block->AppendNewInst(IR::ValueOpcode::WqmU64, {IR::Value(uint64_t {0x11ull})});

	Libs::Graphics::ShaderPixelInputInfo pixel {};
	Spirv::Profile                       profile {};
	profile.maximal_reconvergence = true;
	const auto words = Spirv::EmitProgram(program, {.pixel = &pixel}, 0, profile);
	ValidateModule(words, "EmitProgram pixel WqmU64 with maximal_reconvergence");

	bool has_group_non_uniform = false;
	bool has_ballot_cap        = false;
	bool has_ballot_op         = false;
	bool has_max_reconverge    = false;
	for (size_t at = 5; at < words.size(); at += words[at] >> 16u) {
		const auto op = static_cast<spv::Op>(words[at] & 0xffffu);
		if (op == spv::OpCapability) {
			has_group_non_uniform |= words[at + 1] == spv::CapabilityGroupNonUniform;
			has_ballot_cap |= words[at + 1] == spv::CapabilityGroupNonUniformBallot;
		} else if (op == spv::OpGroupNonUniformBallot) {
			has_ballot_op = true;
		} else if (op == spv::OpExecutionMode && words[at + 2] == spv::ExecutionModeMaximallyReconvergesKHR) {
			has_max_reconverge = true;
		}
	}
	Check(has_group_non_uniform, "pixel EmitProgram WqmU64 missing CapabilityGroupNonUniform");
	Check(has_ballot_cap, "pixel EmitProgram WqmU64 missing CapabilityGroupNonUniformBallot");
	Check(has_ballot_op, "pixel EmitProgram WqmU64 missing OpGroupNonUniformBallot");
	Check(has_max_reconverge, "pixel EmitProgram WqmU64 missing ExecutionModeMaximallyReconvergesKHR");
}

}

int main() {
	for (const uint32_t wave_size: {32u, 64u}) {
		const auto pixel_shader = BuildDirectModule(Libs::Graphics::ShaderType::Pixel, wave_size);
		for (const bool ballot_includes_helpers: {true, false}) {
			CheckPixelActiveIntersection(pixel_shader, PartialQuadLayout(wave_size),
			                             "fragment wave" + std::to_string(wave_size) +
			                                 (ballot_includes_helpers ? " (ballot helpers on)" : " (ballot helpers off)"),
			                             ballot_includes_helpers);
		}
		CheckComputeUnchanged(wave_size);
	}
	CheckEmitProgramPixelCapabilities();
	if (g_failures != 0) {
		std::fprintf(stderr, "%s: %d failure(s)\n", Name, g_failures);
		return 1;
	}
	std::printf("%s: ok\n", Name);
	return 0;
}
