#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInstructions.h"
#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInternal.h"

#include <spirv-tools/libspirv.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace {

namespace IR    = Libs::Graphics::ShaderRecompiler::IR;
namespace CFG   = Libs::Graphics::ShaderRecompiler::CFG;
namespace Spirv = Libs::Graphics::ShaderRecompiler::Spirv;
namespace Emit  = Spirv::Emitter;

constexpr const char* Name = "kyty_shim_quad_live_value";

int g_failures = 0;

void Check(bool ok, const std::string& what) {
	if (ok) return;
	++g_failures;
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, what.c_str());
}

enum class Lane : uint8_t { Absent, Live, Helper };

using Word4 = std::array<uint32_t, 4>;
using Lanes = std::vector<Lane>;

struct Shader {
	std::vector<uint32_t> words;
	uint32_t              wave_size = 32;
	uint32_t              helper    = 0;
	uint32_t              lane      = 0;
	uint32_t              input     = 0;
	uint32_t              own       = 0;
	uint32_t              vote      = 0;
	uint32_t              condition = 0;
	uint32_t              condition_zero = 0;
};

Shader Build(uint32_t wave_size) {
	IR::Program program;
	program.stage     = Libs::Graphics::ShaderType::Pixel;
	program.wave_size = wave_size;
	const Libs::Graphics::ShaderPixelInputInfo pixel {};
	const Spirv::Profile                       profile {};
	Emit::EmitterState                         state(program, {.pixel = &pixel}, profile);
	auto&                                      builder = state.builder;
	builder.RequireCapability(spv::CapabilityShader);
	builder.RequireCapability(spv::CapabilityGroupNonUniform);
	builder.RequireCapability(spv::CapabilityGroupNonUniformBallot);
	const auto u32     = Emit::TypeU32(state);
	const auto boolean = Emit::TypeBool(state);
	Shader     shader;
	shader.wave_size = wave_size;
	shader.helper    = Emit::DefineInterfaceVariable(state, boolean, spv::StorageClassInput, "gl_HelperInvocation");
	builder.AddAnnotation(spv::OpDecorate, shader.helper, spv::DecorationBuiltIn, spv::BuiltInHelperInvocation);
	shader.lane = Emit::DefineInterfaceVariable(state, u32, spv::StorageClassInput, "gl_SubgroupInvocationID");
	builder.AddAnnotation(spv::OpDecorate, shader.lane, spv::DecorationBuiltIn, spv::BuiltInSubgroupLocalInvocationId);
	builder.AddAnnotation(spv::OpDecorate, shader.lane, spv::DecorationFlat);
	shader.input = Emit::DefineInterfaceVariable(state, u32, spv::StorageClassInput, "input");
	builder.AddAnnotation(spv::OpDecorate, shader.input, spv::DecorationFlat);
	builder.AddAnnotation(spv::OpDecorate, shader.input, spv::DecorationLocation, 0u);
	state.helper_invocation_variable            = shader.helper;
	state.subgroup_local_invocation_id_variable = shader.lane;
	state.quad_lanes                            = true;
	Check(Emit::QuadLanes(state), "the test module is a quad-lane pixel program");
	state.main_func   = builder.AllocateId();
	state.entry_label = builder.AllocateId();
	builder.AddFunction(spv::OpFunction, Emit::TypeVoid(state), state.main_func, spv::FunctionControlMaskNone,
	                    Emit::TypeFunction(state));
	Emit::EmitLabel(state, state.entry_label);
	const auto value = builder.AllocateId();
	builder.AddFunction(spv::OpLoad, u32, value, shader.input);
	shader.own        = Emit::QuadLiveValue(state, u32, value);
	{
		// Exercise the production EXECZ/EXECNZ path, not just its
		// QuadLiveValue helper. The condition instruction is an IR value so
		// EmitConditionRef can resolve it; Define maps it to the SPIR-V id
		// loaded from the lane input.
		IR::Block condition_block;
		auto&     predicate_inst = condition_block.AppendNewInst(IR::ValueOpcode::INotEqual32,
		                                                         {IR::Value(0u), IR::Value(0u)});
		auto& condition_inst = condition_block.AppendNewInst(
		    IR::ValueOpcode::ConditionRef, {IR::Value(&predicate_inst)},
		    static_cast<uint64_t>(CFG::BranchCondition::ExecNonZero));
		auto& condition_zero_inst = condition_block.AppendNewInst(
		    IR::ValueOpcode::ConditionRef, {IR::Value(&predicate_inst)},
		    static_cast<uint64_t>(CFG::BranchCondition::ExecZero));
		Emit::ValueEmitContext condition_context(state);
		condition_context.Define(predicate_inst,
		                         Emit::Binary(state, spv::OpINotEqual, boolean, value,
		                                      Emit::ConstantU32(state, 0)));
		shader.condition      = Emit::EmitConditionRef(condition_context, condition_inst);
		shader.condition_zero = Emit::EmitConditionRef(condition_context, condition_zero_inst);
	}
	const auto ballot = builder.AllocateId();
	builder.AddFunction(spv::OpGroupNonUniformBallot, Emit::TypeU32Vector(state, 4), ballot,
	                    Emit::ConstantU32(state, spv::ScopeSubgroup),
	                    Emit::Binary(state, spv::OpINotEqual, boolean, value, Emit::ConstantU32(state, 0)));
	const auto word = [&](uint32_t index) {
		const auto bits = builder.AllocateId();
		builder.AddFunction(spv::OpCompositeExtract, u32, bits, ballot, index);
		return bits;
	};
	auto lanes = word(0);
	if (wave_size == 64u) lanes = Emit::Binary(state, spv::OpBitwiseOr, u32, lanes, word(1));
	shader.vote = Emit::QuadLiveValue(state, u32, lanes);
	builder.AddFunction(spv::OpReturn);
	builder.AddFunction(spv::OpFunctionEnd);
	builder.AddMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
	builder.AddEntryPoint(spv::ExecutionModelFragment, state.main_func, "main", state.interface_variables);
	builder.AddExecutionMode(state.main_func, spv::ExecutionModeOriginUpperLeft);
	shader.words = builder.Build();
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
		messages += message;
		messages += '\n';
	});
	if (!tools.Validate(shader.words)) {
		std::string text;
		tools.Disassemble(shader.words, &text, SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES);
		Check(false, "the quad-lane module validates: " + messages + text);
	}
	return shader;
}

struct Result {
	std::map<uint32_t, std::vector<Word4>> values;
	std::string                            error;

	[[nodiscard]] uint32_t At(uint32_t id, size_t lane) const {
		const auto found = values.find(id);
		return found == values.end() ? 0xbad0bad0u : found->second[lane][0];
	}
};

Result Run(const Shader& shader, const Lanes& lanes, const std::vector<uint32_t>& inputs, uint32_t poison) {
	Result                         result;
	std::map<uint32_t, Word4>      constants;
	const auto&                    words  = shader.words;
	const auto                     count  = lanes.size();
	const Word4                    undefined {poison, poison, poison, poison};
	bool                           inside = false;
	const auto                     active = [&](size_t lane) { return lane < count && lanes[lane] != Lane::Absent; };
	const auto get = [&](uint32_t id, size_t lane) -> Word4 {
		if (const auto found = constants.find(id); found != constants.end()) return found->second;
		if (const auto found = result.values.find(id); found != result.values.end()) return found->second[lane];
		result.error = "the module reads id " + std::to_string(id) + " before defining it";
		return {};
	};
	for (size_t at = 5; at < words.size() && result.error.empty();) {
		const auto length = words[at] >> 16u;
		const auto op     = static_cast<spv::Op>(words[at] & 0xffffu);
		if (length == 0) {
			result.error = "a zero-length instruction";
			break;
		}
		const auto operand = [&](uint32_t index) { return words[at + index]; };
		if (op == spv::OpConstant) constants[operand(2)] = {operand(3), 0, 0, 0};
		if (op == spv::OpConstantTrue) constants[operand(2)] = {1, 0, 0, 0};
		if (op == spv::OpConstantFalse) constants[operand(2)] = {0, 0, 0, 0};
		if (op == spv::OpConstantComposite) {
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
		const auto         id = operand(2);
		std::vector<Word4> out(count, undefined);
		if (op == spv::OpGroupNonUniformBallot) {
			Word4 mask {};
			for (size_t lane = 0; lane < count; lane++) {
				if (active(lane) && get(operand(4), lane)[0] != 0) mask[lane / 32] |= 1u << (lane % 32);
			}
			for (size_t lane = 0; lane < count; lane++) {
				if (active(lane)) out[lane] = mask;
			}
		} else if (op == spv::OpGroupNonUniformQuadBroadcast || op == spv::OpGroupNonUniformShuffle) {
			for (size_t lane = 0; lane < count; lane++) {
				if (!active(lane)) continue;
				const auto index  = get(operand(5), lane)[0];
				const auto source = op == spv::OpGroupNonUniformShuffle ? index : (lane & ~size_t {3}) + index;
				out[lane]         = active(source) ? get(operand(4), source) : undefined;
			}
		} else {
			for (size_t lane = 0; lane < count && result.error.empty(); lane++) {
				if (!active(lane)) continue;
				const bool plain = op != spv::OpLoad && op != spv::OpExtInst && op != spv::OpCompositeConstruct;
				const auto a     = plain && length > 3 ? get(operand(3), lane) : Word4 {};
				const auto b     = plain && op != spv::OpCompositeExtract && length > 4 ? get(operand(4), lane) : Word4 {};
				Word4      r {};
				for (size_t c = 0; c < 4; c++) {
					switch (op) {
						case spv::OpLoad:
							r[c] = c != 0                    ? 0
							       : operand(3) == shader.helper ? (lanes[lane] == Lane::Helper ? 1u : 0u)
							       : operand(3) == shader.lane   ? static_cast<uint32_t>(lane)
							       : operand(3) == shader.input  ? inputs[lane]
							                                     : poison;
							break;
						case spv::OpSelect: r[c] = a[0] != 0 ? b[c] : get(operand(5), lane)[c]; break;
						case spv::OpIEqual: r[c] = a[c] == b[c] ? 1u : 0u; break;
						case spv::OpINotEqual: r[c] = a[c] != b[c] ? 1u : 0u; break;
						case spv::OpUGreaterThanEqual: r[c] = a[c] >= b[c] ? 1u : 0u; break;
						case spv::OpULessThan: r[c] = a[c] < b[c] ? 1u : 0u; break;
						case spv::OpLogicalNot: r[c] = a[c] == 0 ? 1u : 0u; break;
						case spv::OpLogicalAnd: r[c] = (a[c] != 0 && b[c] != 0) ? 1u : 0u; break;
						case spv::OpLogicalOr: r[c] = (a[c] != 0 || b[c] != 0) ? 1u : 0u; break;
						case spv::OpBitwiseAnd: r[c] = a[c] & b[c]; break;
						case spv::OpBitwiseOr: r[c] = a[c] | b[c]; break;
						case spv::OpIAdd: r[c] = a[c] + b[c]; break;
						case spv::OpShiftRightLogical:
						case spv::OpShiftLeftLogical:
							if (b[c] >= 32u) result.error = "a shift by 32 or more";
							r[c] = op == spv::OpShiftRightLogical ? a[c] >> (b[c] & 31u) : a[c] << (b[c] & 31u);
							break;
						case spv::OpCompositeExtract: r[c] = c == 0 ? a[operand(4) & 3u] : 0u; break;
						case spv::OpCompositeConstruct:
							r[c] = 3 + c < length ? get(operand(3 + static_cast<uint32_t>(c)), lane)[0] : 0u;
							break;
						case spv::OpExtInst: {
							const auto x = get(operand(5), lane)[c];
							if (operand(4) == GLSLstd450FindILsb) {
								r[c] = x == 0 ? ~0u : static_cast<uint32_t>(std::countr_zero(x));
							} else {
								result.error = "GLSL.std.450 instruction " + std::to_string(operand(4)) + " is not modelled";
							}
							break;
						}
						default: result.error = "opcode " + std::to_string(static_cast<uint32_t>(op)) + " is not modelled";
					}
				}
				out[lane] = r;
			}
		}
		result.values[id] = std::move(out);
		at += length;
	}
	return result;
}

std::string Describe(const Lanes& lanes) {
	std::string text;
	for (size_t lane = 0; lane < lanes.size(); lane++) {
		if (lane != 0 && lane % 4 == 0) text += ' ';
		text += lanes[lane] == Lane::Absent ? '.' : (lanes[lane] == Lane::Live ? 'L' : 'h');
	}
	return text;
}

Lanes Layout(uint32_t wave_size) {
	constexpr std::array<std::array<Lane, 4>, 8> Quads {{
	    {Lane::Live, Lane::Live, Lane::Live, Lane::Live},
	    {Lane::Absent, Lane::Live, Lane::Live, Lane::Live},
	    {Lane::Absent, Lane::Absent, Lane::Live, Lane::Helper},
	    {Lane::Helper, Lane::Live, Lane::Helper, Lane::Absent},
	    {Lane::Helper, Lane::Helper, Lane::Helper, Lane::Helper},
	    {Lane::Live, Lane::Helper, Lane::Helper, Lane::Helper},
	    {Lane::Absent, Lane::Helper, Lane::Live, Lane::Absent},
	    {Lane::Absent, Lane::Absent, Lane::Absent, Lane::Absent},
	}};
	Lanes lanes;
	for (uint32_t lane = 0; lane < wave_size; lane++) lanes.push_back(Quads[(lane / 4) % Quads.size()][lane % 4]);
	if (wave_size == 64u) lanes[32] = Lane::Absent;
	return lanes;
}

void LiveLanesKeepTheirValues(const Shader& shader, uint32_t poison) {
	const auto            lanes = Layout(shader.wave_size);
	std::vector<uint32_t> inputs;
	for (uint32_t lane = 0; lane < lanes.size(); lane++) inputs.push_back(0x100u + lane);
	const auto run   = Run(shader, lanes, inputs, poison);
	const auto label = "wave" + std::to_string(shader.wave_size) + " poison " + std::to_string(poison) + " [" +
	                   Describe(lanes) + "]";
	Check(run.error.empty(), label + ": " + run.error);
	if (!run.error.empty()) return;
	for (size_t lane = 0; lane < lanes.size(); lane++) {
		if (lanes[lane] == Lane::Absent) continue;
		auto expected = inputs[lane];
		if (lanes[lane] == Lane::Helper) {
			for (size_t mate = lane & ~size_t {3}; mate < (lane & ~size_t {3}) + 4; mate++) {
				if (lanes[mate] == Lane::Live) {
					expected = inputs[mate];
					break;
				}
			}
		}
		const auto got = run.At(shader.own, lane);
		Check(got == expected, label + ": lane " + std::to_string(lane) +
		                           (lanes[lane] == Lane::Live ? " (live)" : " (helper)") + " reads " +
		                           std::to_string(got) + ", expected " + std::to_string(expected));
	}
}

void EveryLaneVotesAlike(const Shader& shader, uint32_t poison, uint32_t set) {
	const auto            lanes = Layout(shader.wave_size);
	std::vector<uint32_t> inputs(lanes.size(), 0u);
	uint64_t              ballot = 0;
	for (uint32_t lane = 0; lane < lanes.size(); lane++) {
		inputs[lane] = (lane % set) == 0 ? 1u : 0u;
		if (lanes[lane] != Lane::Absent && inputs[lane] != 0) ballot |= uint64_t {1} << lane;
	}
	const auto expected = static_cast<uint32_t>(ballot) | static_cast<uint32_t>(ballot >> 32u);
	const auto run      = Run(shader, lanes, inputs, poison);
	const auto label    = "wave" + std::to_string(shader.wave_size) + " poison " + std::to_string(poison) +
	                   " vote over every " + std::to_string(set) + " lane(s)";
	Check(run.error.empty(), label + ": " + run.error);
	if (!run.error.empty()) return;
	for (size_t lane = 0; lane < lanes.size(); lane++) {
		if (lanes[lane] == Lane::Absent) continue;
		const auto got = run.At(shader.vote, lane);
		Check(got == expected, label + ": lane " + std::to_string(lane) + " votes " + std::to_string(got) +
		                           ", the wave's ballot is " + std::to_string(expected));
	}
}

void HelpersDoNotHoldTheExecVote(const Shader& shader, uint32_t poison) {
	const auto            lanes = Layout(shader.wave_size);
	const auto            label = "wave" + std::to_string(shader.wave_size) + " poison " +
	                   std::to_string(poison) + " EXECNZ [" + Describe(lanes) + "]";
	std::vector<uint32_t> helper_true(lanes.size(), 0u);
	std::vector<uint32_t> helpers_clear(lanes.size(), 0u);
	std::vector<uint32_t> live_true(lanes.size(), 0u);
	for (size_t lane = 0; lane < lanes.size(); lane++) {
		helper_true[lane] = lanes[lane] == Lane::Helper ? 1u : 0u;
		live_true[lane]   = lanes[lane] == Lane::Live ? 1u : 0u;
	}
	const auto with_helpers = Run(shader, lanes, helper_true, poison);
	const auto control      = Run(shader, lanes, helpers_clear, poison);
	const auto with_live    = Run(shader, lanes, live_true, poison);
	Check(with_helpers.error.empty() && control.error.empty() && with_live.error.empty(),
	      label + ": " + (with_helpers.error.empty() ? control.error : with_helpers.error));
	if (!with_helpers.error.empty() || !control.error.empty() || !with_live.error.empty()) return;
	const bool any_live = std::ranges::any_of(lanes, [](Lane lane) { return lane == Lane::Live; });
	for (size_t lane = 0; lane < lanes.size(); lane++) {
		if (lanes[lane] == Lane::Absent) continue;
		const auto helper_vote = with_helpers.At(shader.condition, lane);
		const auto control_vote = control.At(shader.condition, lane);
		Check(helper_vote == control_vote,
		      label + ": lane " + std::to_string(lane) + " votes " + std::to_string(helper_vote) +
		          " with a true helper lane, expected " + std::to_string(control_vote) + " without it");
		const auto live_vote = with_live.At(shader.condition, lane);
		const auto expected  = any_live ? 1u : 0u;
		Check(live_vote == expected,
		      label + ": lane " + std::to_string(lane) + " votes " + std::to_string(live_vote) +
		          " for a live lane, expected " + std::to_string(expected));
		const auto zero_helper  = with_helpers.At(shader.condition_zero, lane);
		const auto zero_control = control.At(shader.condition_zero, lane);
		Check(zero_helper == zero_control,
		      label + ": EXECZ lane " + std::to_string(lane) + " votes " + std::to_string(zero_helper) +
		          " with a true helper lane, expected " + std::to_string(zero_control) + " without it");
		const auto zero_live = with_live.At(shader.condition_zero, lane);
		const auto zero_expected = any_live ? 1u : 0u;
		Check(zero_live == zero_expected,
		      label + ": EXECZ lane " + std::to_string(lane) + " votes " + std::to_string(zero_live) +
		          " for live lanes, expected " + std::to_string(zero_expected));
	}
}

void WaterfallEnds(const Shader& shader, uint32_t poison) {
	const auto lanes   = Layout(shader.wave_size);
	auto       in_loop = lanes;
	uint64_t   pending = 0;
	for (size_t lane = 0; lane < lanes.size(); lane++) {
		if (lanes[lane] == Lane::Live) pending |= uint64_t {1} << lane;
	}
	const auto label      = "wave" + std::to_string(shader.wave_size) + " poison " + std::to_string(poison) +
	                   " waterfall [" + Describe(lanes) + "]";
	const auto limit      = 4u * static_cast<uint32_t>(lanes.size());
	uint32_t   iterations = 0;
	bool       running    = true;
	bool       split      = false;
	while (running && iterations < limit) {
		iterations++;
		for (size_t lane = 0; lane < lanes.size(); lane++) {
			if (in_loop[lane] != Lane::Absent && ((pending >> lane) & 1u) != 0) {
				pending &= ~(uint64_t {1} << lane);
				break;
			}
		}
		const std::vector<uint32_t> inputs(lanes.size(), pending != 0 ? 1u : 0u);
		const auto                  run = Run(shader, in_loop, inputs, poison);
		Check(run.error.empty(), label + ": " + run.error);
		if (!run.error.empty()) return;
		bool stays = false;
		bool leaves = false;
		for (size_t lane = 0; lane < lanes.size(); lane++) {
			if (in_loop[lane] == Lane::Absent) continue;
			if (run.At(shader.vote, lane) != 0) {
				stays = true;
			} else {
				leaves        = true;
				in_loop[lane] = Lane::Absent;
			}
		}
		split   = split || (stays && leaves);
		running = stays;
	}
	Check(!split, label + ": the lanes of one wave left the loop on different iterations");
	Check(!running, label + ": the loop still runs after " + std::to_string(limit) + " iterations, lanes " +
	                    std::to_string(pending) + " were never cleared");
}

}

int main() {
	for (const uint32_t wave_size: {32u, 64u}) {
		const auto shader = Build(wave_size);
		for (const uint32_t poison: {0u, 0xdeadbeefu}) {
			LiveLanesKeepTheirValues(shader, poison);
			for (const uint32_t set: {1u, 3u, 1000u}) EveryLaneVotesAlike(shader, poison, set);
			HelpersDoNotHoldTheExecVote(shader, poison);
			WaterfallEnds(shader, poison);
		}
	}
	if (g_failures != 0) {
		std::fprintf(stderr, "%s: %d failure(s)\n", Name, g_failures);
		return 1;
	}
	std::printf("%s: ok\n", Name);
	return 0;
}
