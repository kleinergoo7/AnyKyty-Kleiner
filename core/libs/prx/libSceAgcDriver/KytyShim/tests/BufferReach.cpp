#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

constexpr std::array<uint32_t, 14> Bounded {0xd7460001u, 0x04010c0du, 0x4a02020cu, 0xe0302000u, 0x80000201u,
                                            0xf4200504u, 0xfa000040u, 0xbf8c0070u, 0x4a040414u, 0xe0702004u,
                                            0x80010201u, 0xe070200cu, 0x80010201u, 0xbf810000u};
constexpr std::array<uint32_t, 9>  Unbounded {0xe0302000u, 0x80000200u, 0xbf8c3f70u, 0xe0302000u, 0x80020302u,
                                             0xbf8c3f70u, 0xe0702000u, 0x80010300u, 0xbf810000u};
constexpr std::array<uint32_t, 14> DmaRead {0x340c0082u, 0xd70f6a04u, 0x00020c0au, 0xd5286a05u, 0x01a9000bu,
                                            0xdc308000u, 0x037d0004u, 0xd7460001u, 0x04010c0du, 0x4a02020cu,
                                            0xbf8c3f70u, 0xe0702000u, 0x80010301u, 0xbf810000u};

constexpr uint64_t AddressA = 0x200810000ull;
constexpr uint64_t AddressB = 0x200820000ull;
constexpr uint64_t AddressD = 0x200830000ull;
constexpr uint32_t Format32 = 20u;
constexpr uint32_t Xyzw     = 0xfacu;
constexpr uint32_t UserBase = 12u;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "FAILED: %s\n", what.c_str());
	g_failures++;
}

std::array<uint32_t, 4> Sharp(uint64_t address, uint32_t records, uint32_t stride) {
	return {static_cast<uint32_t>(address), static_cast<uint32_t>((address >> 32u) & 0xffffu) | (stride << 16u), records,
	        Xyzw | (Format32 << 12u) | (1u << 24u) | (3u << 28u)};
}

struct Compiled {
	bool                            ok  = false;
	bool                            dma = false;
	std::vector<IR::BufferResource> buffers;
	std::vector<uint32_t>           user_data;
};

Compiled Compile(std::span<const uint32_t> code, uint32_t stride_a, uint32_t stride_b) {
	Compiled result;
	result.user_data.assign(13, 0u);
	const auto a = Sharp(AddressA, 0x40000000u, stride_a);
	const auto b = Sharp(AddressB, 0x40000000u, stride_b);
	const auto d = Sharp(AddressD, 0x1000u, 0u);
	std::copy(a.begin(), a.end(), result.user_data.begin());
	std::copy(b.begin(), b.end(), result.user_data.begin() + 4);
	std::copy(d.begin(), d.end(), result.user_data.begin() + 8);
	result.user_data[UserBase] = 7u;
	ShaderComputeInputInfo info {};
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	info.group_id[0]        = true;
	info.workgroup_register = 13;
	Recompiler::CompileOptions options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = 0x52u;
	options.dump_ir            = false;
	options.user_data          = result.user_data;
	options.input_info.compute = &info;
	const std::vector<uint32_t> words(code.begin(), code.end());
	const auto source     = Recompiler::PrepareShaderSource(words, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto plan       = IR::ExtractResourcePlan(translated.program);
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization specialization;
	const IR::SrtRuntime       runtime {.user_data = result.user_data};
	if (!IR::MaterializeResources(plan, runtime, snapshot, specialization)) return result;
	auto compiled = Recompiler::CompileProgram(std::move(translated), options, specialization, 0u);
	if (compiled.spirv.empty()) return result;
	result.buffers = compiled.program.info.buffers;
	result.dma     = compiled.program.info.uses_dma;
	result.ok      = true;
	return result;
}

IR::BufferReachDispatch Dispatch(uint32_t groups) {
	return {.groups = {groups, 1u, 1u}, .threads = {64u, 1u, 1u}};
}

void BoundedProgram() {
	const auto program = Compile(Bounded, 4u, 16u);
	Check(program.ok, "bounded: the program compiles");
	if (!program.ok) return;
	const IR::BufferResource *a = nullptr, *b = nullptr, *d = nullptr;
	for (const auto& buffer: program.buffers) {
		if (!buffer.live) continue;
		if (buffer.written) b = &buffer;
		else if (!buffer.reach.empty() && buffer.reach.front().index == IR::BufferReachAffine {}) d = &buffer;
		else a = &buffer;
	}
	Check(a != nullptr && b != nullptr && d != nullptr, "bounded: the three buffers are found");
	if (a == nullptr || b == nullptr || d == nullptr) return;
	Check(a->reach.size() == 1u, "bounded: the read buffer has one reach term");
	Check(b->reach.size() == 1u, "bounded: the two stores of one index merge into one term");
	Check(d->reach.size() == 1u, "bounded: the scalar read has one reach term");
	if (a->reach.size() != 1u || b->reach.size() != 1u || d->reach.size() != 1u) return;
	const auto& read = a->reach.front();
	Check(read.index.constant == 0u && read.index.local == std::array<uint32_t, 3> {1u, 0u, 0u} &&
	          read.index.group == std::array<uint32_t, 3> {64u, 0u, 0u} && read.index.user[0] == 1u &&
	          read.user_registers[0] == UserBase && read.user_registers[1] == IR::BufferReachTerm::NoUserData,
	      "bounded: the read index is user data + 64 x group + thread");
	Check(read.bytes == IR::BufferReachAffine {} && read.width == 4u, "bounded: the read covers one dword per index");
	const auto& write = b->reach.front();
	Check(write.index == read.index && write.bytes.constant == 4u && write.width == 12u,
	      "bounded: the stores at +4 and +12 cover bytes 4 to 16 of the record");
	const auto& scalar = d->reach.front();
	Check(scalar.index == IR::BufferReachAffine {} && scalar.bytes.constant == 0x40u && scalar.width == 4u,
	      "bounded: the scalar read covers bytes 0x40 to 0x44");

	std::vector<uint32_t> user(13, 0u);
	user[UserBase] = 100u;
	const auto reads = IR::BufferReachBytes(a->reach, 4u, Dispatch(10u), user, 0u);
	Check(reads == std::pair<uint64_t, uint64_t> {400u, 2960u}, "evaluate: ten groups of 64 read dwords 100 to 739");
	const auto writes = IR::BufferReachBytes(b->reach, 16u, Dispatch(10u), user, 0u);
	Check(writes == std::pair<uint64_t, uint64_t> {1604u, 11840u}, "evaluate: the writes reach bytes 4 to 16 of records 100 to 739");
	const auto scalars = IR::BufferReachBytes(d->reach, 0u, Dispatch(10u), user, 0u);
	Check(scalars == std::pair<uint64_t, uint64_t> {0x40u, 0x44u}, "evaluate: the scalar read does not depend on the dispatch");
	const auto shifted = IR::BufferReachBytes(a->reach, 4u, Dispatch(10u), std::span {user}.subspan(4), 4u);
	Check(shifted == reads, "evaluate: user data is read relative to its first register");
	user[UserBase] = 0xffffff00u;
	Check(!IR::BufferReachBytes(a->reach, 4u, Dispatch(10u), user, 0u), "evaluate: an index past 32 bits has no reach");
	user[UserBase] = 0x3fffffe0u;
	Check(!IR::BufferReachBytes(a->reach, 4u, Dispatch(1u), user, 0u), "evaluate: a byte address past 32 bits has no reach");
	Check(!IR::BufferReachBytes(a->reach, 4u, Dispatch(10u), std::span {user}.first(12), 0u),
	      "evaluate: missing user data has no reach");
	Check(!IR::BufferReachBytes(a->reach, 4u, Dispatch(0u), user, 0u), "evaluate: an empty dispatch has no reach");
}

void UnboundedProgram() {
	const auto program = Compile(Unbounded, 4u, 4u);
	Check(program.ok, "unbounded: the program compiles");
	if (!program.ok) return;
	uint32_t bounded = 0, unbounded = 0;
	for (const auto& buffer: program.buffers) {
		if (!buffer.live) continue;
		(buffer.reach.empty() ? unbounded : bounded)++;
	}
	Check(bounded == 2u && unbounded == 1u, "unbounded: only the buffer read at a loaded index has no reach");
}

}

void DmaProgram() {
	const auto program = Compile(DmaRead, 4u, 4u);
	Check(program.ok, "dma: the program compiles");
	if (!program.ok) return;
	Check(program.dma, "dma: a per-thread global load makes the program read through the mirror");
	const IR::BufferResource* written = nullptr;
	for (const auto& buffer: program.buffers) {
		if (buffer.live && buffer.written) written = &buffer;
	}
	Check(written != nullptr && written->reach.size() == 1u, "dma: the stored buffer keeps one reach term");
	if (written == nullptr || written->reach.size() != 1u) return;
	const auto& term = written->reach.front();
	Check(term.index.local == std::array<uint32_t, 3> {1u, 0u, 0u} && term.index.group == std::array<uint32_t, 3> {64u, 0u, 0u} &&
	          term.index.user[0] == 1u && term.user_registers[0] == UserBase && term.width == 4u,
	      "dma: the store index is user data + 64 x group + thread");
}

int main() {
	BoundedProgram();
	UnboundedProgram();
	DmaProgram();
	if (g_failures != 0) {
		std::fprintf(stderr, "%d check(s) failed\n", g_failures);
		return 1;
	}
	std::printf("kyty_shim_buffer_reach: ok\n");
	return 0;
}
