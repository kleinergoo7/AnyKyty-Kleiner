#include "common/assert.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/RelativeVgprLowering.h"
#include "graphics/shader/shaderCompiler.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

constexpr uint32_t ShiftLane   = 0x34020082u;
constexpr uint32_t LoadS1Lo    = 0xf4200042u;
constexpr uint32_t LoadS1Hi    = 0xfa000000u;
constexpr uint32_t WaitScalar  = 0xbf8cc07fu;
constexpr uint32_t M0FromS1    = 0xbefc0301u;
constexpr std::array<uint32_t, 8> FillV3ToV10 {0x4a060083u, 0x4a080084u, 0x4a0a0085u, 0x4a0c0086u, 0x4a0e0087u, 0x4a100088u, 0x4a120089u, 0x4a14008au};
constexpr uint32_t MoveRelSrc  = 0x7e048703u;
constexpr uint32_t StoreRawLo  = 0xe0701000u;
constexpr uint32_t StoreRawHi  = 0x80010201u;
constexpr uint32_t WaitAll     = 0xbf8c0000u;
constexpr uint32_t EndProgram  = 0xbf810000u;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "FAILED: %s\n", what.c_str());
	g_failures++;
}

constexpr uint32_t ClearV11      = 0x7e160280u;
constexpr uint32_t ClearS2       = 0xbe820380u;
constexpr uint32_t ClearS3       = 0xbe830380u;
constexpr uint32_t AccumulateV11 = 0x4a161702u;
constexpr uint32_t IncrementS2   = 0x80028102u;
constexpr uint32_t IncrementS3   = 0x80038103u;
constexpr uint32_t BelowFourS2   = 0xbf0a8402u;
constexpr uint32_t BelowFourS3   = 0xbf0a8403u;
constexpr uint32_t LoopBack      = 0xbf85fffbu;
constexpr uint32_t StoreV11Hi    = 0x80010b01u;
constexpr uint32_t RaiseV5By64   = 0x4a0a0ac0u;

Recompiler::TranslateResult Translate(const std::vector<uint32_t>& code, ShaderType stage) {
	ShaderComputeInputInfo      info {};
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	Recompiler::CompileOptions  options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = 0x52u;
	options.input_info.compute = &info;
	const auto source          = Recompiler::PrepareShaderSource(code, options);
	auto       translated      = Recompiler::TranslateProgram(source.decoded, options);
	translated.program.stage   = stage;
	return translated;
}

uint32_t LoweredReads(ShaderType stage) {
	std::vector<uint32_t> code {ShiftLane};
	code.insert(code.end(), FillV3ToV10.begin(), FillV3ToV10.end());
	code.insert(code.end(), {LoadS1Lo, LoadS1Hi, WaitScalar, M0FromS1, MoveRelSrc, StoreRawLo, StoreRawHi, WaitAll, EndProgram});
	auto translated = Translate(code, stage);
	return IR::LowerRelativeVgprs(translated.program);
}

struct WindowStores {
	std::vector<uint32_t> in_loop;
	uint32_t              total = 0;
};

uint32_t WindowStoresIn(const IR::Block& block) {
	return static_cast<uint32_t>(std::ranges::count_if(block, [](const IR::Inst& inst) {
		return inst.GetOpcode() == IR::ValueOpcode::StoreRelativeVgpr && inst.Arg(0).IsImmediate();
	}));
}

WindowStores CountWindowStores() {
	std::vector<uint32_t> code {ShiftLane};
	code.insert(code.end(), FillV3ToV10.begin(), FillV3ToV10.end());
	code.insert(code.end(), {LoadS1Lo, LoadS1Hi, WaitScalar, M0FromS1, ClearV11,
	                         ClearS2, MoveRelSrc, AccumulateV11, IncrementS2, BelowFourS2, LoopBack, RaiseV5By64,
	                         ClearS3, MoveRelSrc, AccumulateV11, IncrementS3, BelowFourS3, LoopBack,
	                         StoreRawLo, StoreV11Hi, WaitAll, EndProgram});
	auto         translated = Translate(code, ShaderType::Compute);
	WindowStores stores;
	if (IR::LowerRelativeVgprs(translated.program) == 0) return stores;
	for (const auto* block: translated.program.blocks) {
		stores.total += WindowStoresIn(*block);
		if (std::ranges::none_of(*block, [](const IR::Inst& inst) {
			    return inst.GetOpcode() == IR::ValueOpcode::LoadRelativeVgpr && !inst.Arg(0).IsImmediate();
		    })) {
			continue;
		}
		stores.in_loop.push_back(WindowStoresIn(*block));
	}
	return stores;
}

std::string Counts(const std::vector<uint32_t>& counts) {
	std::string text;
	for (const auto count: counts) text += (text.empty() ? "" : ", ") + std::to_string(count);
	return "[" + text + "]";
}

}

int main() {
	Common::SoftExitScope soft;
	Check(LoweredReads(ShaderType::Compute) != 0, "a compute shader indexes its M0-relative VGPRs through the per-lane array");
	Check(LoweredReads(ShaderType::Vertex) != 0, "a vertex shader indexes its M0-relative VGPRs through the per-lane array");
	Check(LoweredReads(ShaderType::Pixel) == 0, "a pixel shader keeps its M0-relative VGPR select chains");
	const auto stores = CountWindowStores();
	Check(stores.in_loop.size() == 2u,
	      "both loops of the two-loop program read their M0-relative VGPR through the per-lane array");
	Check(stores.total == 11u,
	      "the second loop stores only the window registers changed since the first loop stored them, got " +
	          std::to_string(stores.total) + " stores in the program");
	Check(stores.in_loop == std::vector<uint32_t> {1u, 1u},
	      "each loop stores only v11, the window register it changes on every iteration, and finds the others stored "
	      "before it, got " + Counts(stores.in_loop) + " stores in the loops");
	if (g_failures != 0) {
		std::fprintf(stderr, "kyty_shim_relative_vgpr_stages: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("kyty_shim_relative_vgpr_stages: ok\n");
	return 0;
}
