#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/spirv.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

constexpr std::array<uint32_t, 31> LoopWords {
    0xf4080600u, 0xfa000100u, 0x7e080d00u, 0x060808f0u, 0x100808ffu, 0x3c800000u, 0x7e0a02f0u, 0x340c0084u,
    0x7e100280u, 0x7e120280u, 0x7e140280u, 0x7e160280u, 0xbe830380u, 0xbf0a0203u, 0xbf84000du, 0x8f248503u,
    0xf40c0200u, 0x48000000u, 0xbf8cc07fu, 0xf09c0f08u, 0x00c20004u, 0xbf8c3f70u, 0x3a100108u, 0x3a120309u,
    0x3a14050au, 0x3a16070bu, 0x80038103u, 0xbf82fff1u, 0xe0781000u, 0x80010806u, 0xbf810000u,
};
constexpr size_t GuestBytes = 0x40000u;
alignas(4096) std::array<uint32_t, GuestBytes / sizeof(uint32_t)> g_guest {};

const uint64_t GuestRegion  = reinterpret_cast<uint64_t>(g_guest.data());
const uint64_t TableAddress = GuestRegion + 0x10000u;
const uint64_t TextureA     = GuestRegion + 0x20000u;
const uint64_t TextureB     = GuestRegion + 0x20100u;
const uint64_t HeapSlots    = GuestRegion + 0x38000u;
const uint64_t SamplerAddress = GuestRegion + 0x3f000u;

constexpr uint32_t Format8888     = 56;
constexpr uint32_t Format8888UInt = 60;
constexpr uint32_t Format32UInt   = 20;
const char*        g_name         = "kyty_shim_heap_read_emission";

int g_failures = 0;

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "%s: FAILED %s\n", g_name, what.c_str());
	g_failures++;
}

void Poke(uint64_t address, uint32_t value) {
	g_guest[(address - GuestRegion) / 4u] = value;
}

bool ReadMemory(void*, uint64_t address, std::span<uint32_t> values) {
	for (size_t index = 0; index < values.size(); ++index) {
		const auto at = address + index * 4u;
		values[index] = at >= GuestRegion && at + 4u <= GuestRegion + GuestBytes ? g_guest[(at - GuestRegion) / 4u] : 0u;
	}
	return true;
}

using Texture = std::array<uint32_t, 8>;

Texture MakeTexture(uint64_t address, uint32_t format) {
	const auto base = address >> 8u;
	return {static_cast<uint32_t>(base), static_cast<uint32_t>((base >> 32u) & 0xffu) | (format << 20u) | (3u << 30u),
	        15u, 0xfacu | (9u << 28u), 0u, 0u, 0u, 0u};
}

struct Heap final: IR::ImageHeapSource {
	std::array<IR::DescriptorValue, 1> kinds;
	std::vector<uint32_t>              fixed_kinds;
	uint64_t                           count   = 0;
	bool                               table   = false;
	bool                               bounded = false;
	int                                asked   = 0;

	bool Acquire(const IR::ImageHeapRequest& request, IR::ImageHeapView& result) override {
		++asked;
		fixed_kinds.assign(request.fixed_kinds.begin(), request.fixed_kinds.end());
		count   = request.count;
		table   = request.table;
		bounded = request.bounded;
		if (request.table || request.fixed_kinds.empty() || request.count == 0u) return false;
		result = {.slots = HeapSlots, .slot_count = 17, .kinds = kinds};
		return true;
	}
};

struct Compiled {
	std::vector<uint32_t> spirv;
	bool                  heap = false;
};

Compiled Compile(uint32_t host_subgroup) {
	ShaderComputeInputInfo info {};
	info.wave_size          = 64;
	info.host_subgroup_size = host_subgroup;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	const std::vector<uint32_t> plan_user_data(16, 0u);
	const std::vector<uint32_t> code(LoopWords.begin(), LoopWords.end());
	Recompiler::CompileOptions  options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = 0x4ea0u + host_subgroup;
	options.dump_ir            = false;
	options.user_data          = plan_user_data;
	options.input_info.compute = &info;
	Compiled result;
	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	auto       plan       = IR::ExtractResourcePlan(translated.program);
	if (plan.info.images.size() != 1 || plan.info.buffers.empty()) {
		Check(false, "the fixture has one image and a buffer");
		return result;
	}
	auto& indirect = plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor;
	if (!indirect) {
		Check(false, "the fixture image is read through a descriptor table");
		return result;
	}
	indirect->table_source = plan.info.buffers.front().source;
	indirect->table_array  = true;
	indirect->table_mask   = 0x7fu;
	indirect->table_offset = 0;
	translated.program.descriptor_sources = plan.descriptor_sources;

	const auto a = MakeTexture(TextureA, Format8888);
	const auto b = MakeTexture(TextureB, Format8888);
	g_guest.fill(0u);
	for (uint32_t i = 0; i < a.size(); ++i) {
		Poke(TableAddress + i * 4u, a[i]);
		Poke(TableAddress + 32u + i * 4u, b[i]);
	}
	std::array<uint32_t, 16> user {};
	user[0] = user[4] = static_cast<uint32_t>(TableAddress);
	user[1] = user[5] = static_cast<uint32_t>(TableAddress >> 32u);
	user[2]           = 3;
	user[6]           = 96;
	user[7]           = 0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u);
	Heap heap;
	heap.kinds[0].dword_count = 8;
	std::copy(a.begin(), a.end(), heap.kinds[0].dwords.begin());
	const IR::SrtRuntime       runtime {.user_data = user, .read_specialization_memory = ReadMemory, .image_heap = &heap};
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization specialization;
	if (!IR::MaterializeResources(plan, runtime, snapshot, specialization)) {
		Check(false, "the fixture materializes on the image heap");
		return result;
	}
	Check(heap.asked == 1 && !heap.table && heap.count == 3u && heap.fixed_kinds == IR::GenericHeapKinds(plan.info.images.front()),
	      "the table of three textures is handed to the heap once, with the fixed typed kinds");
	result.heap  = std::ranges::any_of(specialization.images, [](const auto& image) { return image.heap; });
	result.spirv = Recompiler::CompileProgram(std::move(translated), options, specialization, 0).spirv;
	return result;
}

std::vector<uint32_t> CompileGenericHeap() {
	ShaderComputeInputInfo info {};
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	const std::vector<uint32_t> plan_user_data(16, 0u);
	const std::vector<uint32_t> code(LoopWords.begin(), LoopWords.end());
	Recompiler::CompileOptions  options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = 0x4eb0u;
	options.dump_ir            = false;
	options.user_data          = plan_user_data;
	options.input_info.compute = &info;
	options.generic_graphics   = true;
	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	auto       plan       = IR::ExtractResourcePlan(translated.program);
	if (plan.info.images.size() != 1 || plan.info.buffers.empty() ||
	    !plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor) {
		Check(false, "the generic fixture has one image read through a descriptor table");
		return {};
	}
	auto& indirect        = plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor;
	indirect->table_source = plan.info.buffers.front().source;
	indirect->table_scalar = true;
	indirect->table_array  = false;
	indirect->table_maximum = 2u;
	plan.info.images.front().dimension = Recompiler::Decoder::ImageDimension::Dim2DArray;
	translated.program.descriptor_sources = plan.descriptor_sources;
	IR::ResourceSpecialization shape;
	plan.stage = ShaderType::Pixel;
	const char* reason = nullptr;
	const bool  accepted = IR::GenericGraphicsShape(plan, shape, &reason);
	plan.stage = ShaderType::Compute;
	Check(accepted, std::string("the generic form of a scalar table image is accepted: ") + (reason ? reason : ""));
	if (!accepted) return {};
	const auto children = std::ranges::count_if(shape.images, [](const auto& image) {
		return image.heap && image.indirect_root == 0u;
	});
	Check(children == 7, "the 2D array heap root carries six fixed kinds");
	return Recompiler::CompileProgram(std::move(translated), options, shape, 0).spirv;
}

struct GenericTable {
	std::vector<uint32_t> spirv;
	uint32_t              capacity      = 0;
	bool                  bound         = false;
	uint32_t              live_capacity = 0;
	bool                  bank          = false;
};

GenericTable CompileGenericTable(uint32_t entries, uint32_t recorded) {
	ShaderComputeInputInfo info {};
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	const std::vector<uint32_t> plan_user_data(16, 0u);
	const std::vector<uint32_t> code(LoopWords.begin(), LoopWords.end());
	Recompiler::CompileOptions  options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = 0x4ec0u + entries + (recorded != 0u ? 0x10000u : 0u);
	options.dump_ir            = false;
	options.user_data          = plan_user_data;
	options.input_info.compute = &info;
	options.generic_graphics   = true;
	GenericTable result;
	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	auto       plan       = IR::ExtractResourcePlan(translated.program);
	if (plan.info.images.size() != 1 || plan.info.buffers.empty() ||
	    !plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor) {
		Check(false, "the generic table fixture has one image read through a descriptor table");
		return result;
	}
	auto& indirect         = plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor;
	indirect->table_source = plan.info.buffers.front().source;
	indirect->table_array  = true;
	indirect->table_scalar = false;
	indirect->table_mask   = 0x7ffffffu << 5u;
	indirect->table_offset = 0;
	translated.program.descriptor_sources = plan.descriptor_sources;
	plan.stage = ShaderType::Pixel;
	IR::ResourceSpecialization shape;
	const char* reason = nullptr;
	const std::array<uint32_t, 1> recorded_tables {recorded};
	const bool  accepted = IR::GenericGraphicsShape(plan, shape, &reason, recorded_tables);
	Check(accepted, std::string("the generic form of a table image is accepted: ") + (reason ? reason : ""));
	if (!accepted) return result;
	result.capacity = shape.images.front().table_capacity;

	g_guest.fill(0u);
	for (uint32_t entry = 0; entry < entries; ++entry) {
		auto texture = MakeTexture(TextureA + entry * 0x100u, entry % 7u == 3u ? Format8888UInt : Format8888);
		if (entry % 5u == 4u) texture[3] = 0xfacu | (11u << 28u);
		for (uint32_t i = 0; i < texture.size(); ++i) Poke(TableAddress + entry * 32u + i * 4u, texture[i]);
	}
	std::array<uint32_t, 16> user {};
	user[0] = user[4] = static_cast<uint32_t>(TableAddress);
	user[1] = user[5] = static_cast<uint32_t>(TableAddress >> 32u);
	user[2]           = entries;
	user[6]           = entries * 32u;
	user[7]           = 0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u);
	const IR::SrtRuntime       runtime {.user_data = user, .read_specialization_memory = ReadMemory};
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization live;
	result.bound = IR::MaterializeGenericGraphics(plan, runtime, snapshot, live, shape);
	if (result.bound && !live.images.empty() && !snapshot.graphics_image_banks.empty()) {
		result.live_capacity = live.images.front().table_capacity;
		result.bank          = snapshot.graphics_image_banks.front() == live.images.front().table_mapping_offset;
	}
	plan.stage   = ShaderType::Compute;
	result.spirv = Recompiler::CompileProgram(std::move(translated), options, shape, 0).spirv;
	return result;
}

std::vector<uint32_t> PixelTableCode(Recompiler::Decoder::ImageDimension dimension) {
	const uint32_t dim = dimension == Recompiler::Decoder::ImageDimension::Dim1D   ? 0u
	                     : dimension == Recompiler::Decoder::ImageDimension::Dim3D ? 2u
	                                                                              : 1u;
	return {0xd7650008u, 0x000100c1u, 0xd7660008u, 0x000210c1u, 0x7e0402f0u, 0x7e0602f0u, 0x7e0802f0u, 0xf4080704u,
	        0xfa000000u, 0xbe8c047eu, 0x7e080508u, 0xd4c2000au, 0x00021004u, 0xbe8e240au, 0x8f058504u, 0xf42c0500u,
	        0x0a000000u, 0xbf8cc07fu, 0xf0800f00u | (dim << 3u), 0x00e50402u, 0xbf8c3f70u, 0x7e180304u, 0x7e1a0305u,
	        0x7e1c0306u, 0x7e1e0307u, 0x89fe0e7eu, 0xbf89ffefu, 0xbefe040cu, 0xf800180fu, 0x0f0e0d0cu, 0xbf810000u};
}

struct PixelTable {
	bool                  array          = false;
	uint32_t              small_capacity = 0;
	uint32_t              capacity       = 0;
	bool                  dimension      = false;
	bool                  small_bound    = false;
	bool                  bound          = false;
	std::vector<uint32_t> spirv;
};

PixelTable CompilePixelTable(Recompiler::Decoder::ImageDimension dimension, uint32_t entries) {
	ShaderPixelInputInfo pixel {};
	pixel.target_output_mode[0] = 1;
	const std::vector<uint32_t> plan_user_data(16, 0u);
	const auto                  code = PixelTableCode(dimension);
	Recompiler::CompileOptions  options;
	options.stage            = ShaderType::Pixel;
	options.dump_ir          = false;
	options.user_data        = plan_user_data;
	options.input_info.pixel = &pixel;
	options.shader_hash      = 0x7ab0u + static_cast<uint32_t>(dimension);
	options.generic_graphics = true;
	PixelTable result;
	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto plan       = IR::ExtractResourcePlan(translated.program);
	if (plan.info.images.size() != 1u) {
		Check(false, "the pixel table fixture reads one image");
		return result;
	}
	const auto& indirect = plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor;
	result.array         = indirect && indirect->table_array;
	result.dimension     = plan.info.images.front().dimension == dimension;
	IR::ResourceSpecialization small;
	IR::ResourceSpecialization shape;
	const std::array<uint32_t, 1> recorded {512u};
	if (!IR::GenericGraphicsShape(plan, small) || !IR::GenericGraphicsShape(plan, shape, nullptr, recorded)) {
		Check(false, "the generic form of a pixel stage reading an unbounded table is accepted");
		return result;
	}
	result.small_capacity = small.images.front().table_capacity;
	result.capacity       = shape.images.front().table_capacity;

	g_guest.fill(0u);
	const uint32_t type = dimension == Recompiler::Decoder::ImageDimension::Dim1D   ? 8u
	                      : dimension == Recompiler::Decoder::ImageDimension::Dim3D ? 10u
	                                                                               : 9u;
	for (uint32_t entry = 0; entry < entries; ++entry) {
		auto texture = MakeTexture(TextureA + entry * 0x100u, entry % 7u == 3u ? Format8888UInt : Format8888);
		texture[3]   = 0xfacu | ((entry % 5u == 4u ? 11u : type) << 28u);
		for (uint32_t i = 0; i < texture.size(); ++i) Poke(TableAddress + entry * 32u + i * 4u, texture[i]);
	}
	constexpr std::array<uint32_t, 4> sampler {0x0u, 0x1000u, 0u, 0u};
	for (uint32_t i = 0; i < sampler.size(); ++i) Poke(SamplerAddress + i * 4u, sampler[i]);
	std::array<uint32_t, 16> user {};
	user[0] = static_cast<uint32_t>(TableAddress);
	user[1] = static_cast<uint32_t>(TableAddress >> 32u);
	user[2] = entries * 32u;
	user[3] = 0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u);
	user[8] = static_cast<uint32_t>(SamplerAddress);
	user[9] = static_cast<uint32_t>(SamplerAddress >> 32u);
	const IR::SrtRuntime runtime {.user_data = user, .read_specialization_memory = ReadMemory};
	{
		IR::ResourceSnapshot       snapshot;
		IR::ResourceSpecialization live;
		result.small_bound = IR::MaterializeGenericGraphics(plan, runtime, snapshot, live, small);
	}
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization live;
	result.bound = IR::MaterializeGenericGraphics(plan, runtime, snapshot, live, shape);
	result.spirv = Recompiler::CompileProgram(std::move(translated), options, shape, 0).spirv;
	return result;
}

void CheckPixelTable(Recompiler::Decoder::ImageDimension dimension, const char* what) {
	const auto table = CompilePixelTable(dimension, 300u);
	const std::string label = std::string("pixel table ") + what;
	Check(table.array && table.dimension, label + ": the waterfall over an unbounded key reads a table array");
	Check(table.small_capacity == 256u && !table.small_bound,
	      label + ": without a recorded capacity the form keeps 256 slots and does not bind 301 slots");
	Check(table.capacity == 512u && table.bound,
	      label + ": a table recorded at 512 slots serves a live table of mixed kinds from the generic form");
	Check(!table.spirv.empty(), label + ": the program compiles");
	if (table.spirv.empty()) return;
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
		messages += message;
		messages += '\n';
	});
	Check(tools.Validate(table.spirv), label + ": the module validates: " + messages);
	std::printf("%s: %s: capacity %u, %zu words\n", g_name, label.c_str(), table.capacity, table.spirv.size());
}

struct Instruction {
	uint32_t                  op = 0;
	std::span<const uint32_t> words;
};

std::vector<Instruction> Parse(const std::vector<uint32_t>& spirv) {
	std::vector<Instruction> instructions;
	for (size_t at = 5; at < spirv.size();) {
		const auto count = spirv[at] >> 16u;
		if (count == 0u || at + count > spirv.size()) break;
		instructions.push_back({spirv[at] & 0xffffu, std::span(spirv).subspan(at, count)});
		at += count;
	}
	return instructions;
}

void CheckModule(const Compiled& compiled, const char* what) {
	const std::string label = what;
	Check(compiled.heap, label + ": the image is read through the heap");
	Check(!compiled.spirv.empty(), label + ": the program compiles");
	if (compiled.spirv.empty()) return;
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
		messages += message;
		messages += '\n';
	});
	Check(tools.Validate(compiled.spirv), label + ": the module validates: " + messages);
	const auto                   instructions = Parse(compiled.spirv);
	std::map<uint32_t, uint32_t> sets, bindings;
	for (const auto& inst: instructions) {
		if (inst.op != spv::OpDecorate || inst.words.size() < 4u) continue;
		if (inst.words[2] == spv::DecorationDescriptorSet) sets[inst.words[1]] = inst.words[3];
		if (inst.words[2] == spv::DecorationBinding) bindings[inst.words[1]] = inst.words[3];
	}
	uint32_t reads = 0;
	for (const auto& [id, set]: sets) {
		if (set == IR::ImageHeapSet && bindings[id] == IR::ImageHeapReadsBinding) reads = id;
	}
	Check(reads != 0u, label + ": the heap read bitmap is declared at the heap set, binding 1");
	std::vector<uint32_t> chains;
	for (const auto& inst: instructions) {
		if (inst.op == spv::OpAccessChain && inst.words.size() > 3u && inst.words[3] == reads) chains.push_back(inst.words[2]);
	}
	size_t atomics = 0, size = 0, elects = 0, broadcasts = 0, heap_loads = 0;
	for (size_t at = 0; at < instructions.size(); ++at) {
		const auto& inst = instructions[at];
		elects += inst.op == spv::OpGroupNonUniformElect;
		broadcasts += inst.op == spv::OpGroupNonUniformBroadcastFirst;
		if (inst.op != spv::OpAtomicOr || std::ranges::find(chains, inst.words[3]) == chains.end()) continue;
		++atomics;
		auto first = at;
		while (first > 0 && !(instructions[first].op == spv::OpAccessChain && instructions[first].words[3] == reads)) --first;
		size = at - first + 7u;
	}
	for (const auto& inst: instructions) {
		heap_loads += inst.op == spv::OpLoad && inst.words.size() > 4u &&
		              (inst.words[4] & spv::MemoryAccessAlignedMask) != 0u && inst.words.size() == 6u;
	}
	Check(atomics != 0u, label + ": every heap access ORs its slot bit into the bitmap");
	Check(elects >= atomics && broadcasts >= atomics, label + ": the bit is set once per subgroup after a vote");
	std::printf("%s: %s: %zu heap read marks, %zu SPIR-V instructions each (element mask, address, load, test, vote, OR, merges), %zu words\n",
	            g_name, what, atomics, size, compiled.spirv.size());
	(void)heap_loads;
}

void CheckGenericHeap(const std::vector<uint32_t>& spirv) {
	Check(!spirv.empty(), "generic heap: the program compiles");
	if (spirv.empty()) return;
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
		messages += message;
		messages += '\n';
	});
	Check(tools.Validate(spirv), "generic heap: the module validates: " + messages);
	const auto                   instructions = Parse(spirv);
	std::map<uint32_t, uint32_t> ints;
	size_t                       uint_images = 0, sint_images = 0, float_images = 0, six_way = 0;
	for (const auto& inst: instructions) {
		if (inst.op == spv::OpTypeInt && inst.words.size() == 4u) ints[inst.words[1]] = inst.words[3];
	}
	for (const auto& inst: instructions) {
		if (inst.op == spv::OpTypeImage && inst.words.size() > 3u) {
			const auto sampled = ints.find(inst.words[2]);
			if (sampled == ints.end()) ++float_images;
			else if (sampled->second == 0u) ++uint_images;
			else ++sint_images;
		}
		if (inst.op == spv::OpSwitch && (inst.words.size() - 3u) / 2u >= 5u) ++six_way;
	}
	Check(float_images != 0u && uint_images != 0u && sint_images != 0u,
	      "generic heap: float, uint and sint heap images are declared for the fixed kinds");
	Check(six_way != 0u, "generic heap: the access switches over the six fixed arms");
	std::printf("%s: generic heap: %zu float, %zu uint and %zu sint image types, %zu six-way switches, %zu words\n", g_name,
	            float_images, uint_images, sint_images, six_way, spirv.size());
}

void CheckBoundedTableDrops() {
	ShaderComputeInputInfo info {};
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	const std::vector<uint32_t> plan_user_data(16, 0u);
	const std::vector<uint32_t> code(LoopWords.begin(), LoopWords.end());
	Recompiler::CompileOptions  options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = 0x4ec0u;
	options.dump_ir            = false;
	options.user_data          = plan_user_data;
	options.input_info.compute = &info;
	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	auto       plan       = IR::ExtractResourcePlan(translated.program);
	if (plan.info.images.size() != 1 || plan.info.buffers.empty() ||
	    !plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor) {
		Check(false, "bounded table drops: the fixture has one image read through a descriptor table");
		return;
	}
	auto& indirect         = plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor;
	indirect->table_source  = plan.info.buffers.front().source;
	indirect->table_scalar  = true;
	indirect->table_array   = false;
	indirect->table_maximum = 3u;
	auto& root     = plan.info.images.front();
	root.dimension = Recompiler::Decoder::ImageDimension::Dim2DArray;

	const auto typed = [](uint64_t address, Prospero::ImageType type) {
		auto words = MakeTexture(address, Format8888);
		words[3]   = 0xfacu | (static_cast<uint32_t>(type) << 28u);
		IR::DescriptorValue value {.dword_count = 8u};
		std::copy(words.begin(), words.end(), value.dwords.begin());
		return value;
	};
	const std::array<IR::DescriptorValue, 4> entries {
	    typed(TextureA, Prospero::ImageType::kColor2DArray), typed(TextureB, Prospero::ImageType::kColor2D),
	    typed(TextureB + 0x100u, Prospero::ImageType::kColor3D), typed(TextureA + 0x100u, Prospero::ImageType::kCube)};
	const std::array<bool, 4> dropped {false, true, true, false};
	g_guest.fill(0u);
	for (uint32_t entry = 0; entry < entries.size(); ++entry) {
		for (uint32_t i = 0; i < 8u; ++i) Poke(TableAddress + entry * 32u + i * 4u, entries[entry].dwords[i]);
	}
	std::array<uint32_t, 16> user {};
	user[0] = user[4] = static_cast<uint32_t>(TableAddress);
	user[1] = user[5] = static_cast<uint32_t>(TableAddress >> 32u);
	user[2] = user[6] = static_cast<uint32_t>(entries.size() * 32u);
	user[3] = user[7] = 0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u);
	Heap heap;
	const IR::SrtRuntime       runtime {.user_data = user, .read_specialization_memory = ReadMemory, .image_heap = &heap};
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization specialization;
	if (!IR::MaterializeResources(plan, runtime, snapshot, specialization)) {
		Check(false, "bounded table drops: the bounded table materializes on the image heap");
		return;
	}
	Check(heap.asked == 1 && !heap.table && heap.bounded && heap.count != 0u && heap.fixed_kinds == IR::GenericHeapKinds(root),
	      "bounded table drops: the table is handed to the heap once, bounded, with the fixed typed kinds");
	Check(!specialization.images.empty() && specialization.images.front().heap &&
	          specialization.images.front().table_capacity == 0u,
	      "bounded table drops: the image is read through the heap, without a table capacity");
	const auto children = std::span(snapshot.images).subspan(plan.info.images.size());
	const auto mapping  = specialization.images.empty() ? UINT32_MAX : specialization.images.front().indirect_mapping_offset;
	Check(mapping != UINT32_MAX && mapping + 3u <= snapshot.flattened_srt.size() &&
	          snapshot.flattened_srt[mapping + 1u] == static_cast<uint32_t>(HeapSlots) &&
	          snapshot.flattened_srt[mapping + 2u] == static_cast<uint32_t>(HeapSlots >> 32u),
	      "bounded table drops: the dispatch data carries the heap slots");
	for (uint32_t entry = 0; entry < entries.size(); ++entry) {
		const auto label = "bounded table drops: entry " + std::to_string(entry);
		Check(std::ranges::find(children, entries[entry]) == children.end(), label + ": no table entry is copied into the module");
		Check(IR::BoundedTableDropsImage(root, entries[entry]) == dropped[entry],
		      label + (dropped[entry] ? ": the heap reads a texture of another dimension as null"
		                              : ": the heap keeps a texture of the root dimension"));
	}
	IR::DescriptorValue null {.dword_count = 8u};
	Check(IR::BoundedTableDropsImage(root, null), "bounded table drops: a null descriptor is dropped");
	auto packed = entries[0];
	packed.dwords[1] = (packed.dwords[1] & ~(0x1ffu << 20u)) | (static_cast<uint32_t>(Prospero::BufferFormat::k11_11_10UNorm) << 20u);
	Check(!IR::BoundedTableDropsImage(root, packed),
	      "bounded table drops: a texture the heap cannot type but the exact form renders is not dropped");
	std::printf("%s: bounded table drops: %zu fixed kinds for %zu entries, %llu slots requested\n", g_name, children.size(),
	            entries.size(), static_cast<unsigned long long>(heap.count));
}

void CheckSmallGenericTable(const GenericTable& table) {
	Check(table.capacity == 256u && !table.bound,
	      "generic table without a recorded large table: the form keeps 256 slots and does not bind 301 slots");
}

void CheckGenericTable(const GenericTable& table, uint32_t entries) {
	const auto label = "generic table of " + std::to_string(entries) + " entries";
	Check(table.capacity == IR::MaxIndirectDescriptorProbes,
	      label + ": a table recorded at 32768 slots takes the ceiling capacity");
	Check(table.bound, label + ": the live table of mixed kinds is served by the generic form");
	Check(table.live_capacity == std::bit_ceil(std::max(entries + 1u, 256u)) && table.bank,
	      label + ": the live table keeps its own capacity and its mapping is read at run time");
	Check(!table.spirv.empty(), label + ": the program compiles");
	if (table.spirv.empty()) return;
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
		messages += message;
		messages += '\n';
	});
	Check(tools.Validate(table.spirv), label + ": the module validates: " + messages);
	const auto                   instructions = Parse(table.spirv);
	std::map<uint32_t, uint32_t> constants;
	for (const auto& inst: instructions) {
		if (inst.op == spv::OpConstant && inst.words.size() == 4u) constants[inst.words[2]] = inst.words[3];
	}
	size_t ceiling_arrays = 0;
	for (const auto& inst: instructions) {
		if (inst.op != spv::OpTypeArray || inst.words.size() != 4u) continue;
		const auto length = constants.find(inst.words[3]);
		ceiling_arrays += length != constants.end() && length->second >= IR::MaxIndirectDescriptorProbes;
	}
	Check(ceiling_arrays != 0u, label + ": the table image array holds the ceiling capacity");
	std::printf("%s: %s: capacity %u, live capacity %u, %zu words\n", g_name, label.c_str(), table.capacity,
	            table.live_capacity, table.spirv.size());
}

}

int main() {
	try {
		ShaderInit();
		CheckModule(Compile(64u), "wave64 on 64 lanes");
		CheckModule(Compile(32u), "wave64 on 32 lanes");
		CheckGenericHeap(CompileGenericHeap());
		CheckBoundedTableDrops();
		CheckSmallGenericTable(CompileGenericTable(300u, 0u));
		for (const uint32_t entries: {300u, 2047u}) CheckGenericTable(CompileGenericTable(entries, 32768u), entries);
		CheckPixelTable(Recompiler::Decoder::ImageDimension::Dim2D, "2D");
		CheckPixelTable(Recompiler::Decoder::ImageDimension::Dim1D, "1D");
		CheckPixelTable(Recompiler::Decoder::ImageDimension::Dim3D, "3D");
	} catch (const std::exception& error) {
		Check(false, std::string("stopped: ") + error.what());
	}
	if (g_failures != 0) {
		std::fprintf(stderr, "%s: %d failure(s)\n", g_name, g_failures);
		return 1;
	}
	std::printf("%s: ok\n", g_name);
	return 0;
}
