#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/pipelineInputAudit.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/Serialize.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#endif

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

constexpr uint64_t GuestRegion   = 0x200800000ull;
constexpr size_t   GuestBytes    = 0x40000u;
constexpr uint64_t TableAddress  = 0x200810000ull;
constexpr uint64_t TextureA      = 0x200820000ull;
constexpr uint64_t TextureB      = 0x200820100ull;
constexpr uint64_t TextureC      = 0x200820200ull;
constexpr uint64_t OutputAddress = 0x200830000ull;
constexpr uint32_t Format8888    = 56;
constexpr uint32_t Format32UInt  = 20;

int       g_failures = 0;
uint32_t* g_guest    = nullptr;

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "FAILED: %s\n", what.c_str());
	g_failures++;
}

void CheckComputeQueueKeys() {
	ShaderInit();
	std::array<uint32_t, 2> code {0u, 0xbf810000u};
	HW::ComputeShaderInfo regs {};
	regs.cs_regs.data_addr = reinterpret_cast<uintptr_t>(code.data());
	const auto key = [&](bool async, bool indirect) {
		ShaderComputeInputInfo input {};
		input.async_compute              = async;
		input.dispatch_thread_dimensions = indirect;
		input.dispatch_indirect_threads  = indirect;
		PrepareProgram(regs, input);
		std::vector<uint32_t> words;
		BuildStageStaticKey(input, words);
		return words;
	};
	for (const auto instruction: {0xbf800000u, 0xb9031818u, 0xb9070a18u, 0xbe802102u}) {
		code[0] = instruction;
		ShaderMapUserData(regs.cs_regs.data_addr, {.type = Prospero::ShaderBinaryType::kCs,
		                                          .code_size_bytes = sizeof(code)});
		Check(key(false, false) == key(true, false), "the compute queue stays out of the program key");
		Check(key(false, false) == key(false, true), "the dispatch mode stays out of the program key");
	}
}

using Texture = std::array<uint32_t, 8>;

Texture MakeTexture(uint64_t address, uint32_t format) {
	const auto base = address >> 8u;
	return {static_cast<uint32_t>(base), static_cast<uint32_t>((base >> 32u) & 0xffu) | (format << 20u) | (3u << 30u),
	        15u, 0xfacu | (9u << 28u), 0u, 0u, 0u, 0u};
}

bool MapGuest() {
#if defined(_WIN32)
	g_guest = static_cast<uint32_t*>(VirtualAlloc(reinterpret_cast<void*>(GuestRegion), GuestBytes,
	                                              MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
	void* mapped = mmap(reinterpret_cast<void*>(GuestRegion), GuestBytes, PROT_READ | PROT_WRITE,
	                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	g_guest      = mapped == MAP_FAILED ? nullptr : static_cast<uint32_t*>(mapped);
#endif
	return g_guest == reinterpret_cast<uint32_t*>(GuestRegion);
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

struct Plan {
	ShaderComputeInputInfo info {};
	IR::ResourcePlan       plan;
};

Plan Translate() {
	Plan result;
	auto& info              = result.info;
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	const std::vector<uint32_t> user_data(16, 0u);
	const std::vector<uint32_t> code(LoopWords.begin(), LoopWords.end());
	Recompiler::CompileOptions  options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = 0x9e1u;
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &info;
	const auto source          = Recompiler::PrepareShaderSource(code, options);
	auto       translated      = Recompiler::TranslateProgram(source.decoded, options);
	result.plan                = IR::ExtractResourcePlan(translated.program);
	return result;
}

struct Materialized {
	bool                       ok = false;
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization specialization;
};

Materialized Materialize(const IR::ResourcePlan& plan, const std::vector<Texture>& table,
                         uint32_t stride = 0, uint32_t bounds = 3, std::array<uint32_t, 16>* kept = nullptr) {
	std::fill_n(g_guest, GuestBytes / 4u, 0u);
	for (uint32_t entry = 0; entry < table.size(); ++entry) {
		for (uint32_t word = 0; word < 8u; ++word) Poke(TableAddress + entry * 32u + word * 4u, table[entry][word]);
	}
	const std::array<uint32_t, 4> sampler {0x12u, 0u, 0u, 0u};
	for (uint32_t word = 0; word < 4u; ++word) Poke(TableAddress + 0x100u + word * 4u, sampler[word]);
	std::array<uint32_t, 16> user_data {};
	user_data[0] = static_cast<uint32_t>(TableAddress);
	user_data[1] = static_cast<uint32_t>(TableAddress >> 32u);
	user_data[2] = static_cast<uint32_t>(table.size());
	user_data[4] = static_cast<uint32_t>(OutputAddress);
	user_data[5] = static_cast<uint32_t>(OutputAddress >> 32u) | (stride << 16u);
	user_data[6] = stride ? 64u : 64u * 16u;
	user_data[7] = 0xfacu | (Format32UInt << 12u) | (1u << 24u) | (bounds << 28u);
	const IR::SrtRuntime runtime {.user_data = user_data, .read_specialization_memory = ReadMemory};
	Materialized         result;
	result.ok = IR::MaterializeResources(plan, runtime, result.snapshot, result.specialization);
	if (kept != nullptr) *kept = user_data;
	return result;
}

void LazyReadiness(const IR::ResourcePlan& plan, const IR::ResourceSpecialization& floats,
                   const IR::ResourceSpecialization& widened, const Texture& a, const Texture& c, bool on) {
	std::array<uint32_t, 16> user_data {};
	const auto live = Materialize(plan, {a, c}, 0, 3, &user_data);
	if (!live.ok) return;
	const IR::SrtRuntime runtime {.user_data = user_data, .read_specialization_memory = ReadMemory};
	const auto           start = IR::PushData::StartFor(0u, 0u);
	const std::array<IR::ComputeModuleState, 2> modules {{{.specialization = &floats, .push_start = start},
	                                                       {.specialization = &widened, .push_start = start}}};
	std::array<int, 2> asked {};
	bool               ready = true;
	const IR::ComputeModuleProbe probe {.built          = [](size_t) { return true; },
	                                    .pipeline_ready = [&](size_t index) {
		                                    ++asked[index];
		                                    return ready;
	                                    }};
	auto resources = live.snapshot;
	auto choice = IR::ServeComputeDispatch(plan, modules, SIZE_MAX, SIZE_MAX, false, resources, live.specialization,
	                                       runtime, 0u, &probe);
	Check(choice.index == (on ? 1u : SIZE_MAX), "the widened module serves the Uint dispatch");
	Check(asked[0] == 0, "a module that cannot hold the dispatch is never asked whether its pipeline is ready");
	Check(asked[1] == (on ? 1 : 0), "the module that holds the dispatch is asked once");
	ready     = false;
	asked     = {};
	resources = live.snapshot;
	choice = IR::ServeComputeDispatch(plan, modules, SIZE_MAX, SIZE_MAX, false, resources, live.specialization, runtime,
	                                  0u, &probe);
	Check(choice.index == SIZE_MAX, "a module still compiling does not serve");
	Check(asked[0] == 0 && asked[1] == (on ? 1 : 0), "a module still compiling is asked once per dispatch");
}

uint32_t ChildFor(const IR::ResourceSpecialization& specialization, const IR::ResourceSnapshot& snapshot,
                  uint32_t key) {
	const auto& root    = specialization.images[0];
	const auto  offset  = root.indirect_mapping_offset;
	const auto  count   = snapshot.flattened_srt[offset];
	for (uint32_t entry = 0; entry < count; ++entry) {
		if (snapshot.flattened_srt[offset + 1u + entry * 2u] != key) continue;
		const auto ordinal = snapshot.flattened_srt[offset + 2u + entry * 2u];
		if (ordinal == 0u) return 0u;
		uint32_t seen = 0;
		for (uint32_t index = 1; index < specialization.images.size(); ++index) {
			if (specialization.images[index].indirect_root == 0u && ++seen == ordinal) return index;
		}
		return UINT32_MAX;
	}
	return 0u;
}

bool SameTexture(const IR::DescriptorValue& value, const Texture& texture) {
	return std::equal(texture.begin(), texture.end(), value.dwords.begin());
}

void ReadyModuleGuards(const IR::ResourcePlan& plan, const IR::ResourceSpecialization& widened,
                       const Texture& a, const Texture& c) {
	std::array<uint32_t, 16> user_data {};
	const auto live = Materialize(plan, {a, c}, 0, 3, &user_data);
	Check(live.ok, "the guarded dispatch materializes");
	if (!live.ok) return;
	const IR::SrtRuntime runtime {.user_data = user_data, .read_specialization_memory = ReadMemory};
	constexpr uint32_t cursor = 4u;
	const auto start = IR::PushData::StartFor(cursor, 0u);
	std::array<IR::ComputeModuleState, 1> modules {{{.specialization = &widened, .push_start = start}}};
	int ready_queries = 0;
	const IR::ComputeModuleProbe probe {.built = [&](size_t index) { return modules[index].built; },
	                                    .pipeline_ready = [&](size_t index) {
		                                    ++ready_queries;
		                                    return modules[index].pipeline_ready;
	                                    }};
	const auto serve = [&](bool calls = false) {
		auto resources = live.snapshot;
		ready_queries = 0;
		const auto choice = IR::ServeComputeDispatch(plan, modules, SIZE_MAX, SIZE_MAX, calls, resources,
		                                             live.specialization, runtime, cursor, &probe);
		if (choice.index != SIZE_MAX) {
			const auto child = ChildFor(widened, resources, 1u);
			Check(child != 0u && child < resources.images.size() && SameTexture(resources.images[child], c),
			      "ready reuse binds the Uint descriptor to the widened module's slot");
		}
		return choice.index;
	};
	Check(serve() == 0u && ready_queries == 1, "an absent exact variant reuses the ready compatible module");
	modules[0].built = false;
	Check(serve() == SIZE_MAX && ready_queries == 0, "an unbuilt module is rejected before pipeline lookup");
	modules[0].built = true;
	modules[0].push_start = start + 1u;
	Check(serve() == SIZE_MAX && ready_queries == 0, "a wrong push layout is rejected before pipeline lookup");
	modules[0].push_start = start;
	modules[0].shared = true;
	Check(serve() == SIZE_MAX && ready_queries == 0, "a shared module is excluded from compatible reuse");
	modules[0].shared = false;
	modules[0].pipeline_ready = false;
	Check(serve() == SIZE_MAX && ready_queries == 1, "an unfinished pipeline is queried only once per dispatch");
	modules[0].pipeline_ready = true;
	Check(serve(true) == SIZE_MAX && ready_queries == 0, "a shader with calls cannot use compatible reuse");
	Check(serve() == 0u && ready_queries == 1, "rejected dispatches do not poison a later ready reuse");
}

struct TestImageHeap final: IR::ImageHeapSource {
	std::array<IR::DescriptorValue, 1> kinds;
	std::vector<uint32_t> rebound_mapping;
	bool allow_direct = false;
	bool allow_rebind = true;

	bool Acquire(const IR::ImageHeapRequest& request, IR::ImageHeapView& result) override {
		if (!allow_direct || !request.table || request.count != 3u) return false;
		result = {.slots = TableAddress, .slot_count = 17, .kinds = kinds};
		return true;
	}

	bool AcquireList(const IR::ImageHeapList& request, IR::ImageHeapView& result) override {
		if (!allow_rebind || request.table == nullptr) return false;
		rebound_mapping = request.table->mapping;
		result = {.slots = TableAddress, .slot_count = 17, .kinds = kinds};
		return true;
	}
};

void CheckImageTableLifetime(IR::ResourcePlan& plan, IR::SrtRuntime runtime) {
	std::vector<size_t> reads;
	runtime.userdata = &reads;
	runtime.read_specialization_memory = [](void* userdata, uint64_t address, std::span<uint32_t> words) {
		if (address == TableAddress) static_cast<std::vector<size_t>*>(userdata)->push_back(words.size());
		return ReadMemory(nullptr, address, words);
	};

	IR::ResourceSpecialization specialization;
	IR::ResourceSnapshot snapshot;
	const auto capture = [&] {
		reads.clear();
		const bool ok = IR::MaterializeResources(plan, runtime, snapshot, specialization);
		Check(ok && snapshot.image_tables.size() == 1, "capture materializes one image table");
		Check(reads == std::vector<size_t>{24}, "capture reads all three descriptors including their upper words");
		return ok && snapshot.image_tables.size() == 1;
	};

	plan.info.images[0].r128 = true;
	if (!capture()) return;
	auto retained = snapshot;
	const std::weak_ptr<const IR::ImageTableSnapshot> observed = retained.image_tables.front();
	const auto& first = *retained.image_tables.front();
	const auto initial_id = first.slots_id;
	const auto original = first.raw[7];
	const auto old_mapping = first.mapping;
	const auto old_slots = first.slots;
	if (!capture()) return;
	Check(snapshot.image_tables.front() == retained.image_tables.front(), "unchanged table reuses the previous snapshot");
	snapshot = {};
	if (!capture()) return;
	Check(snapshot.image_tables.front() == retained.image_tables.front(), "cache hit shares the retained image table");
	{
		auto unavailable = runtime;
		unavailable.read_specialization_memory = [](void*, uint64_t address, std::span<uint32_t> words) {
			return address != TableAddress && ReadMemory(nullptr, address, words);
		};
		auto previous = snapshot;
		IR::ResourceSpecialization unused;
		Check(!IR::MaterializeResources(plan, unavailable, previous, unused),
		      "a cached table cannot hide a rejected guest read");
	}
	for (uint32_t change = 1; change <= 8; ++change) {
		Poke(TableAddress + 7u * 4u, original ^ change);
		if (!capture()) return;
		const auto& current = *snapshot.image_tables.front();
		Check(current.slots_id != initial_id && current.raw[7] == (original ^ change),
		      "a mutation of an unused R128 word produces a fresh capture");
		Check(current.mapping == old_mapping && current.slots == old_slots,
		      "an unused R128 word preserves slots and entry order");
	}
	Check(first.raw[7] == original && first.mapping == old_mapping && first.slots == old_slots,
	      "the retained snapshot survives mutation and cache eviction");
	retained = {};
	Check(observed.expired(), "evicted table is released with its last snapshot");
	Poke(TableAddress + 7u * 4u, original);
}

void CheckStoredLayout(IR::CompiledShaderInfo built, const char* what) {
	IR::Writer writer;
	IR::IoAll(writer, built);
	IR::Reader reader {writer.bytes};
	IR::CompiledShaderInfo restored;
	IR::IoAll(reader, restored);
	Check(!writer.failure.Failed() && reader.ok && reader.bytes.empty() && restored.bindings == built.bindings &&
	          restored.bindings.ShaderDataDwords() == built.bindings.ShaderDataDwords(),
	      std::string("a module read back from the shader store keeps the shader data layout of its ") + what);
}

struct FixedKindsHeap final: IR::ImageHeapSource {
	uint32_t requests = 0;
	bool     fixed    = true;

	bool Acquire(const IR::ImageHeapRequest& request, IR::ImageHeapView& result) override {
		fixed = fixed && !request.table && request.step == 32u && request.fixed_kinds.size() == 3u;
		++requests;
		result = {.slots = TableAddress, .slot_count = 17};
		return true;
	}
};

bool HeapForm(const IR::ResourceSpecialization& specialization) {
	return specialization.images.size() == 4u &&
	       std::ranges::all_of(specialization.images, [](const auto& image) {
		       return image.heap && image.indirect_root == 0u && image.table_capacity == 0u &&
		              image.indirect_search_iterations == 0u;
	       });
}

void CheckHeapTableLayout() {
	ShaderComputeInputInfo info {};
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	const std::vector<uint32_t> user_data(16, 0u);
	const std::vector<uint32_t> code(LoopWords.begin(), LoopWords.end());
	Recompiler::CompileOptions  options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = 0x9e2u;
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &info;
	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	auto       plan       = IR::ExtractResourcePlan(translated.program);
	if (plan.info.images.size() != 1 || plan.info.buffers.empty() ||
	    !plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor) {
		Check(false, "the bank fixture has one image read through a descriptor table");
		return;
	}
	auto& indirect         = *plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor;
	indirect.table_source  = plan.info.buffers.front().source;
	indirect.table_array   = true;
	indirect.table_mask    = 0x7fu;
	indirect.table_offset  = 0;
	translated.program.descriptor_sources = plan.descriptor_sources;
	const auto a = MakeTexture(TextureA, Format8888);
	const auto b = MakeTexture(TextureB, Format8888);
	std::fill_n(g_guest, GuestBytes / 4u, 0u);
	for (uint32_t i = 0; i < a.size(); ++i) {
		Poke(TableAddress + i * 4u, a[i]);
		Poke(TableAddress + 32u + i * 4u, b[i]);
	}
	std::array<uint32_t, 16> user {};
	user[0] = user[4] = static_cast<uint32_t>(TableAddress);
	user[1] = user[5] = static_cast<uint32_t>(TableAddress >> 32u);
	user[2] = 3;
	user[6] = 96;
	user[7] = 0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u);
	FixedKindsHeap heap;
	const IR::SrtRuntime runtime {.user_data = user, .read_specialization_memory = ReadMemory, .image_heap = &heap};
	Materialized table;
	table.ok = IR::MaterializeResources(plan, runtime, table.snapshot, table.specialization);
	Check(table.ok && HeapForm(table.specialization) && table.snapshot.image_tables.empty() &&
	          table.snapshot.graphics_image_banks.empty() && heap.fixed && heap.requests == 1u,
	      "a compute image table is translated once into the heap with three fixed kinds");
	if (!table.ok || !HeapForm(table.specialization)) return;
	const auto  mapping = table.specialization.images[0].indirect_mapping_offset;
	const auto& flat    = table.snapshot.flattened_srt;
	Check(mapping + 3u <= flat.size() && flat[mapping] == 17u && flat[mapping + 1u] == static_cast<uint32_t>(TableAddress) &&
	          flat[mapping + 2u] == static_cast<uint32_t>(TableAddress >> 32u),
	      "the shader data points at the translated heap slots");
	user[6] = 32;
	Materialized shorter;
	shorter.ok = IR::MaterializeResources(plan, runtime, shorter.snapshot, shorter.specialization);
	const IR::SrtRuntime no_heap {.user_data = user, .read_specialization_memory = ReadMemory};
	Materialized unbound;
	unbound.ok = IR::MaterializeResources(plan, no_heap, unbound.snapshot, unbound.specialization);
	Check(shorter.ok && unbound.ok && shorter.specialization == table.specialization &&
	          unbound.specialization == table.specialization,
	      "a shorter table and a missing heap keep the variant");
	auto compiled = Recompiler::CompileProgram(std::move(translated), options, table.specialization, 0);
	const auto& bindings = compiled.program.bindings;
	Check(!compiled.spirv.empty() && compiled.program.info.uses_image_heap && bindings.image_bank_count == 0u &&
	          !bindings.UsesRuntimeTables(),
	      "the module reads the image heap without banks or run-time tables");
	CheckStoredLayout(std::move(compiled.program).TakeCompiledInfo(), "heap tables");
}

void CheckStoredFormatLayout() {
	constexpr std::array<uint32_t, 7> words {0x34020082u, 0xe0001000u, 0x80000201u, 0xbf8c0000u,
	                                         0xe0701000u, 0x80010201u, 0xbf810000u};
	ShaderComputeInputInfo info {};
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	const std::vector<uint32_t> user_data(16, 0u);
	const std::vector<uint32_t> code(words.begin(), words.end());
	Recompiler::CompileOptions  options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = 0x9e3u;
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &info;
	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto plan       = IR::ExtractResourcePlan(translated.program);
	const auto sharp      = [](uint64_t address) {
		return std::array<uint32_t, 4> {static_cast<uint32_t>(address), static_cast<uint32_t>((address >> 32u) & 0xffffu),
		                                64u * 4u, 0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u)};
	};
	std::array<uint32_t, 16> sharps {};
	const auto input  = sharp(TextureA);
	const auto output = sharp(OutputAddress);
	std::copy(input.begin(), input.end(), sharps.begin());
	std::copy(output.begin(), output.end(), sharps.begin() + 4);
	const IR::SrtRuntime       runtime {.user_data = sharps};
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization specialization;
	const auto formatted = std::ranges::find_if(plan.info.buffers, &IR::BufferResource::formatted);
	Check(IR::MaterializeResources(plan, runtime, snapshot, specialization) && formatted != plan.info.buffers.end() &&
	          specialization.buffers.size() == plan.info.buffers.size(),
	      "the format fixture reads one formatted buffer");
	if (formatted == plan.info.buffers.end() || specialization.buffers.size() != plan.info.buffers.size()) return;
	specialization.buffers[static_cast<size_t>(formatted - plan.info.buffers.begin())].packed_stride |=
	    IR::RuntimeBufferFormat;
	auto compiled = Recompiler::CompileProgram(std::move(translated), options, specialization, 0);
	Check(!compiled.spirv.empty() && compiled.program.bindings.format_count != 0,
	      "a buffer format read at run time takes its place in the shader data");
	CheckStoredLayout(std::move(compiled.program).TakeCompiledInfo(), "buffer formats read at run time");
}

void CheckRetainedImageTableMappings(IR::ResourcePlan& plan, IR::SrtRuntime runtime, uint32_t entries) {
	constexpr auto   measured_table = GuestRegion + GuestBytes;
	constexpr size_t descriptor_words = Texture {}.size();
	std::vector<uint32_t> backing(entries * descriptor_words);
	for (uint32_t entry = 0; entry < entries; ++entry) {
		const auto texture = MakeTexture(TextureA + (entry % 128u) * 256u, Format8888);
		std::ranges::copy(texture, backing.begin() + entry * descriptor_words);
	}

	auto user = std::vector<uint32_t>(runtime.user_data.begin(), runtime.user_data.end());
	user[4] = static_cast<uint32_t>(measured_table);
	user[5] = static_cast<uint32_t>(measured_table >> 32u);
	user[6] = static_cast<uint32_t>(backing.size() * sizeof(uint32_t));
	auto& root = plan.info.images.front();
	root.r128 = true;
	plan.descriptor_sources[root.source].indirect_descriptor->table_mask = user[6] - 1u;
	TestImageHeap heap;
	runtime.image_heap = &heap;
	runtime.user_data = user;
	runtime.userdata = &backing;
	runtime.read_specialization_memory = [](void* userdata, uint64_t address, std::span<uint32_t> words) {
		const auto& table = *static_cast<const std::vector<uint32_t>*>(userdata);
		if (address >= measured_table && (address - measured_table) % sizeof(uint32_t) == 0) {
			const auto offset = (address - measured_table) / sizeof(uint32_t);
			if (offset < table.size() && words.size() <= table.size() - offset) {
				std::ranges::copy(std::span(table).subspan(offset, words.size()), words.begin());
				return true;
			}
		}
		return ReadMemory(nullptr, address, words);
	};

	for (const bool mutate_ignored_word: {false, true}) {
		std::array<Materialized, 10> retained;
		std::vector<const IR::ImageTableSnapshot*> captures;
		size_t raw_bytes = 0;
		size_t slot_bytes = 0;
		size_t mapping_bytes = 0;
		size_t flattened_mapping_bytes = 0;
		size_t flattened_size_bytes = 0;
		size_t flattened_capacity_bytes = 0;
		for (size_t index = 0; index < retained.size(); ++index) {
			backing[7] = mutate_ignored_word ? static_cast<uint32_t>(index + 1u) : 0u;
			auto& [ok, snapshot, specialization] = retained[index];
			ok = IR::MaterializeResources(plan, runtime, snapshot, specialization);
			if (!ok || snapshot.image_tables.size() != 1u || specialization.images.empty()) {
				Check(false, "independent materialization captures one large fixed image table");
				return;
			}
			const auto* capture = snapshot.image_tables.front().get();
			const auto& first = *retained.front().snapshot.image_tables.front();
			Check(capture->raw.size() == backing.size() && capture->raw[7] == backing[7] &&
			          capture->slots.size() == 129u && capture->slots == first.slots &&
			          capture->mapping.size() == entries + 1u && capture->mapping == first.mapping,
			      "retained captures preserve the table mapping and record the original descriptor words");

			const auto shader_offset = specialization.images.front().table_mapping_offset;
			const auto offset        = shader_offset != IR::RuntimeTableMapping ? shader_offset
			                           : snapshot.graphics_image_banks.empty() ? IR::RuntimeTableMapping
			                                                                   : snapshot.graphics_image_banks.front();
			const auto flattened = std::span(snapshot.flattened_srt);
			const auto words = capture->mapping.size();
			const auto padded = (words + IR::StableSrtWords - 1u) / IR::StableSrtWords * IR::StableSrtWords;
			Check(offset <= flattened.size() && padded <= flattened.size() - offset &&
			          std::ranges::equal(flattened.subspan(offset, words), capture->mapping) &&
			          std::ranges::all_of(flattened.subspan(offset + words, padded - words),
			                              [](uint32_t word) { return word == 0u; }),
			      "each flattened table preserves its mapping and zero padding at the shader's offset");
			Check(padded > words && flattened.size() == offset + padded &&
			          snapshot.flattened_srt.capacity() <= offset + padded,
			      "a single padded image table retains no more than its prefix and padded mapping size");
			if (std::ranges::find(captures, capture) == captures.end()) {
				captures.push_back(capture);
				raw_bytes += capture->raw.capacity() * sizeof(uint32_t);
				slot_bytes += capture->slots.capacity() * sizeof(IR::DescriptorValue);
				mapping_bytes += capture->mapping.capacity() * sizeof(uint32_t);
			}
			flattened_mapping_bytes += capture->mapping.size() * sizeof(uint32_t);
			flattened_size_bytes += flattened.size_bytes();
			flattened_capacity_bytes += snapshot.flattened_srt.capacity() * sizeof(uint32_t);
			Check(captures.size() == (mutate_ignored_word ? index + 1u : 1u),
			      "unchanged descriptors share a capture and distinct raw words retain separate captures");
			if (index == 2u || index + 1u == retained.size()) {
				std::printf("retained image tables: entries=%u snapshots=%zu ignored_word_changes=%u captures=%zu "
				            "raw_bytes=%zu slot_bytes=%zu mapping_bytes=%zu flattened_mapping_bytes=%zu "
				            "flattened_size_bytes=%zu flattened_capacity_bytes=%zu\n",
				            entries, index + 1u, static_cast<unsigned>(mutate_ignored_word), captures.size(),
				            raw_bytes, slot_bytes, mapping_bytes, flattened_mapping_bytes, flattened_size_bytes,
				            flattened_capacity_bytes);
			}
		}
	}
}

void TableOnHeap(bool on) {
	auto fixture = Translate();
	auto& plan = fixture.plan;
	Check(plan.info.images.size() == 1 && !plan.info.buffers.empty(), "fixture has a source image and buffer");
	if (plan.info.images.size() != 1 || plan.info.buffers.empty()) return;
	auto& indirect = plan.descriptor_sources[plan.info.images.front().source].indirect_descriptor;
	Check(indirect.has_value(), "fixture has an indirect image source");
	if (!indirect) return;
	indirect->table_source = plan.info.buffers.front().source;
	indirect->table_array = true;
	indirect->table_mask = 0x7fu;
	indirect->table_offset = 0;

	const auto a = MakeTexture(TextureA, Format8888);
	const auto b = MakeTexture(TextureB, Format8888);
	std::fill_n(g_guest, GuestBytes / 4u, 0u);
	for (uint32_t i = 0; i < a.size(); ++i) {
		Poke(TableAddress + i * 4u, a[i]);
		Poke(TableAddress + 32u + i * 4u, b[i]);
	}
	std::array<uint32_t, 16> user {};
	user[0] = user[4] = static_cast<uint32_t>(TableAddress);
	user[1] = user[5] = static_cast<uint32_t>(TableAddress >> 32u);
	user[2] = 3;
	user[6] = 96;
	user[7] = 0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u);
	FixedKindsHeap heap;
	const IR::SrtRuntime runtime {.user_data = user, .read_specialization_memory = ReadMemory, .image_heap = &heap};
	Materialized natural;
	Materialized fallback;
	natural.ok  = IR::MaterializeResources(plan, runtime, natural.snapshot, natural.specialization);
	fallback.ok = IR::MaterializeFallbackResources(plan, runtime, fallback.snapshot, fallback.specialization);
	Check(natural.ok && fallback.ok && HeapForm(natural.specialization) &&
	          natural.specialization.images == fallback.specialization.images,
	      "the natural and the fallback materializations read the table through one heap form");
	if (!natural.ok || !fallback.ok) return;
	Check(IR::AlignResources(plan, natural.snapshot, natural.specialization, fallback.specialization, nullptr) == on,
	      "the fallback serves the natural dispatch");
	const std::array<const IR::ResourceSpecialization*, 1> known {&natural.specialization};
	Materialized again;
	again.ok = IR::MaterializeFallbackResources(plan, runtime, again.snapshot, again.specialization, known);
	Check(again.ok && again.specialization == fallback.specialization,
	      "a fallback rebuilt with the natural recipe among the known recipes is the same");
	plan.stage = ShaderType::Pixel;
	TestImageHeap refusing;
	CheckImageTableLifetime(plan, {.user_data = user, .read_specialization_memory = ReadMemory, .image_heap = &refusing});
	plan.stage = ShaderType::Compute;
	const auto original_width = plan.info.images.front().r128;
	const auto original_mask = indirect->table_mask;
	CheckRetainedImageTableMappings(plan, runtime, 4096u);
	CheckRetainedImageTableMappings(plan, runtime, 65536u);
	plan.info.images.front().r128 = original_width;
	indirect->table_mask = original_mask;
}

void CheckBufferBounds(const IR::ResourcePlan& plan, const Texture& texture, bool on) {
	for (const auto mode: {0u, 1u}) {
		const auto live = Materialize(plan, {texture}, 16, mode);
		const auto previous = Materialize(plan, {texture}, 16, 1u - mode);
		Check(live.ok && previous.ok && live.specialization != previous.specialization,
		      "the two live descriptors require different buffer bounds");
		if (!live.ok || !previous.ok) return;
		auto ready = previous.specialization;
		IR::ReadStridesAtRunTime(plan, ready);
		IR::ResourceSnapshot aligned;
		const bool fits = IR::AlignResources(plan, live.snapshot, live.specialization, ready, &aligned);
		Check(fits == on && (!fits || aligned.buffers == live.snapshot.buffers),
		      "a runtime stride pipeline binds the current descriptor in either bounds mode");
		Check(!IR::AlignResources(plan, live.snapshot, live.specialization, previous.specialization, nullptr),
		      "a baked stride pipeline keeps its own bounds mode");
		const auto exact = Materialize(plan, {texture}, 16, 3);
		Check(exact.ok && IR::AlignResources(plan, exact.snapshot, exact.specialization, ready, nullptr) == on,
		      "runtime stride pipelines accept exact byte range checks");
		auto swizzled = ready;
		swizzled.buffers.front().packed_stride ^= 1u << 14u;
		Check(!IR::AlignResources(plan, live.snapshot, live.specialization, swizzled, nullptr),
		      "swizzled addressing keeps its own pipeline");
		const auto zero = Materialize(plan, {texture}, 0, 0);
		Check(zero.ok && !IR::AlignResources(plan, zero.snapshot, zero.specialization, ready, nullptr),
		      "zero stride out-of-bounds accesses keep their own pipeline");
	}
}

void FallbackFirstOnlyBeyondArms(const IR::ResourcePlan& table_plan, const IR::ResourceSpecialization& table_spec, bool on);

void Generic(bool on) {
	const auto program = Translate();
	const auto& plan   = program.plan;
	Check(plan.info.images.size() == 1u, "the shader plans one image root");
	if (plan.info.images.size() != 1u) return;
	const auto* source = &plan.descriptor_sources[plan.info.images[0].source];
	Check(source->indirect_descriptor && source->indirect_descriptor->sources.empty() &&
	          !source->indirect_descriptor->key_count.IsEmpty(),
	      "the image root reads a table of descriptors with a counted key");
	if (!source->indirect_descriptor) return;
	const auto a = MakeTexture(TextureA, Format8888);
	const auto b = MakeTexture(TextureB, Format8888);
	const auto c = MakeTexture(TextureC, Format32UInt);

	CheckBufferBounds(plan, a, on);
	const auto floats = Materialize(plan, {a, b});
	const auto plain  = Materialize(plan, {a, a});
	const auto mixed  = Materialize(plan, {a, c});
	Check(floats.ok && plain.ok && mixed.ok, "the three tables materialize");
	if (!floats.ok || !plain.ok || !mixed.ok) return;
	Check(floats.specialization.images[0].indirect_root == 0u &&
	          floats.specialization.images[0].indirect_search_iterations != 0u &&
	          floats.specialization.images.size() == 16u,
	      "two Float descriptors make a searched root with fifteen candidates");
	Check(plain.specialization.images.size() == 1u &&
	          plain.specialization.images[0].indirect_root == IR::ImageResource::NoIndirectImage,
	      "one descriptor makes a plain root");
	Check(mixed.specialization.images.size() == 16u &&
	          mixed.specialization.images[1].numeric_class == Prospero::TextureNumericClass::Uint,
	      "a Uint descriptor makes Uint candidates");
	Check(!(plain.specialization == floats.specialization) && !(mixed.specialization == floats.specialization),
	      "the three tables have three keys");

	IR::ResourceSnapshot aligned;
	const bool same = IR::AlignResources(plan, floats.snapshot, floats.specialization, floats.specialization, &aligned);
	Check(same == on, "a module serves its own shape");
	if (same) {
		Check(aligned.flattened_srt == floats.snapshot.flattened_srt && aligned.images[0] == floats.snapshot.images[0] &&
		          aligned.images[1] == floats.snapshot.images[1] && SameTexture(aligned.images[1], b),
		      "serving its own shape keeps its tables and the descriptors its keys reach");
	}

	const bool served = IR::AlignResources(plan, plain.snapshot, plain.specialization, floats.specialization, &aligned);
	Check(served == on, "a plain root runs on the searched module");
	if (served) {
		const auto offset = floats.specialization.images[0].indirect_mapping_offset;
		Check(aligned.images.size() == floats.specialization.images.size(), "the snapshot takes the module's layout");
		Check(SameTexture(aligned.images[0], a), "the root keeps the dispatch's descriptor");
		Check(aligned.flattened_srt.size() == floats.snapshot.flattened_srt.size() && aligned.flattened_srt[offset] == 0u,
		      "the plain root searches an empty table, so every key reaches the root");
		Check(std::all_of(aligned.images.begin() + 1, aligned.images.end(),
		                  [](const IR::DescriptorValue& value) { return value.dwords[0] == 0u; }),
		      "candidates the dispatch never reaches are null");
	}
	Check(!IR::AlignResources(plan, floats.snapshot, floats.specialization, plain.specialization, nullptr),
	      "a searched root never runs on the plain module");
	Check(!IR::AlignResources(plan, mixed.snapshot, mixed.specialization, floats.specialization, nullptr),
	      "a Uint candidate never runs on Float candidates");
	Check(!IR::AlignResources(plan, floats.snapshot, floats.specialization, mixed.specialization, nullptr),
	      "a Float candidate never runs on Uint candidates");

	IR::ResourceSpecialization                         widened;
	if (!on) {
		uint32_t readiness = 0;
		const std::array modules {IR::ComputeModuleState {.specialization = &mixed.specialization}};
		const IR::ComputeModuleProbe probe {
		    .built = [&](size_t) { ++readiness; return true; },
		    .pipeline_ready = [&](size_t) { ++readiness; return true; }};
		auto snapshot = mixed.snapshot;
		const auto choice = IR::ServeComputeDispatch(plan, modules, SIZE_MAX, SIZE_MAX, false, snapshot,
		                                             mixed.specialization, IR::SrtRuntime {}, 0u, &probe);
		Check(choice.index == SIZE_MAX && choice.align.step == IR::ServeRefusal::Step::Disabled &&
		          choice.rebind.step == IR::ServeRefusal::Step::Disabled,
		      "disabled compute variants reject a ready compatible module");
		Check(readiness == 0u, "disabled compute variants never probe module readiness");
	}
	const std::array<const IR::ResourceSpecialization*, 1> known {&floats.specialization};
	const bool widens = IR::WidenSpecialization(plan, mixed.snapshot, mixed.specialization, known, widened);
	Check(widens == on, "a new shape widens over the known one");
	if (!widens) return;
	const auto count = [&](Prospero::TextureNumericClass type) {
		return std::count_if(widened.images.begin() + 1, widened.images.end(),
		                     [&](const auto& image) { return image.numeric_class == type; });
	};
	Check(count(Prospero::TextureNumericClass::Uint) == 31 && count(Prospero::TextureNumericClass::Float) == 15,
	      "the widened shape holds the known Float candidates and room for twice the new Uint ones");
	Check(widened.images[0].indirect_mapping_offset == floats.specialization.images[0].indirect_mapping_offset,
	      "the widened table starts where the SRT ends");

	const bool takes_mixed = IR::AlignResources(plan, mixed.snapshot, mixed.specialization, widened, &aligned);
	Check(takes_mixed, "the widened module serves the dispatch that made it");
	if (takes_mixed) {
		const auto child = ChildFor(widened, aligned, 1u);
		Check(child != 0u && child != UINT32_MAX && SameTexture(aligned.images[child], c) &&
		          widened.images[child].numeric_class == Prospero::TextureNumericClass::Uint,
		      "key 1 reaches the Uint descriptor in a Uint slot");
		Check(ChildFor(widened, aligned, 0u) == 0u, "key 0 reaches the root");
	}
	const bool takes_floats = IR::AlignResources(plan, floats.snapshot, floats.specialization, widened, &aligned);
	Check(takes_floats, "the widened module serves the Float shape");
	if (takes_floats) {
		const auto child = ChildFor(widened, aligned, 1u);
		Check(child != 0u && child != UINT32_MAX && SameTexture(aligned.images[child], b) &&
		          widened.images[child].numeric_class == Prospero::TextureNumericClass::Float,
		      "key 1 reaches the second Float descriptor in a Float slot");
	}
	Check(IR::AlignResources(plan, plain.snapshot, plain.specialization, widened, nullptr),
	      "the widened module serves the plain shape");
	LazyReadiness(plan, floats.specialization, widened, a, c, on);
	ReadyModuleGuards(plan, widened, a, c);
	FallbackFirstOnlyBeyondArms(plan, floats.specialization, on);
}

void FallbackFirstOnlyBeyondArms(const IR::ResourcePlan& table_plan, const IR::ResourceSpecialization& table_spec, bool on) {
	constexpr std::array<uint32_t, 8> words {0x7e000280u, 0x7e020280u, 0xf0001f08u, 0x00000200u,
	                                         0xbf8c3f70u, 0xe0780000u, 0x80020200u, 0xbf810000u};
	ShaderComputeInputInfo info;
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	std::array<uint32_t, 16> user_data {};
	const auto texture = MakeTexture(TextureA, Format32UInt);
	std::copy(texture.begin(), texture.end(), user_data.begin());
	user_data[8]  = static_cast<uint32_t>(OutputAddress);
	user_data[9]  = static_cast<uint32_t>(OutputAddress >> 32u);
	user_data[10] = 64u;
	user_data[11] = 0xfacu | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u);
	const std::vector<uint32_t> code(words.begin(), words.end());
	Recompiler::CompileOptions  options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = 0x9e2u;
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &info;
	const auto source     = Recompiler::PrepareShaderSource(code, options);
	auto       translated = Recompiler::TranslateProgram(source.decoded, options);
	const auto plan       = IR::ExtractResourcePlan(translated.program);
	const IR::SrtRuntime       runtime {.user_data = user_data, .read_specialization_memory = ReadMemory};
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization natural;
	Check(plan.info.images.size() == 1u && IR::MaterializeResources(plan, runtime, snapshot, natural),
	      "a program with one direct image materializes");
	if (natural.images.size() != 1u) return;
	Check(IR::NeedsComputeFallback(plan, natural), "a direct sampled image gives the program a fallback with arms");
	Check(!IR::ComputeFallbackFirst(plan, natural),
	      "a fallback needed only for image arms is not built before the natural variant");
	Check(IR::ComputeFallbackFirst(table_plan, table_spec) == IR::NeedsComputeFallback(table_plan, table_spec),
	      "a fallback needed for a table of descriptors is still built first");
	{
		constexpr uint32_t OverflowSlots = 8193u;
		auto overflow_dense = natural;
		overflow_dense.images[0].heap                       = false;
		overflow_dense.images[0].table                      = IR::ImageResource::NoImageTable;
		overflow_dense.images[0].table_capacity             = 0u;
		overflow_dense.images[0].table_mapping_offset       = 0u;
		overflow_dense.images[0].table_entry_mask           = 0u;
		overflow_dense.images[0].indirect_search_iterations = 0u;
		overflow_dense.images[0].indirect_mapping_offset    = 0u;
		overflow_dense.images[0].indirect_root              = 0u;
		overflow_dense.images.resize(1u + OverflowSlots, overflow_dense.images[0]);
		Check(IR::ComputeFallbackFirst(plan, overflow_dense) && IR::NeedsComputeFallback(plan, overflow_dense),
		      "oversized dense specialization requires fallback first");
		auto overflow_non_dense = overflow_dense;
		overflow_non_dense.images[0].indirect_root = IR::ImageResource::NoIndirectImage;
		Check(!IR::ComputeFallbackFirst(plan, overflow_non_dense) && IR::NeedsComputeFallback(plan, overflow_non_dense),
		      "oversized non-dense specialization still skips fallback first");
	}
	(void)on;
}

}

static void CheckPipelineInputFingerprints() {
	using namespace PipelineInputAudit;
	VkDescriptorSetLayoutBinding binding {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
	VkDescriptorSetLayoutCreateInfo set {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	set.bindingCount = 1;
	set.pBindings = &binding;
	const auto original = DescriptorLayout(set);
	const auto copy = binding;
	set.pBindings = &copy;
	Check(original && original == DescriptorLayout(set), "layout audit ignores host addresses");
	set.pBindings = &binding;
	binding.descriptorCount = 2;
	Check(original != DescriptorLayout(set), "layout audit detects descriptor count changes");
	binding = copy;
	VkDescriptorBindingFlags flag = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
	VkDescriptorSetLayoutBindingFlagsCreateInfo flags {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
	flags.bindingCount = 1;
	flags.pBindingFlags = &flag;
	set.pNext = &flags;
	Check(original != DescriptorLayout(set), "layout audit includes binding flags");
	VkBaseInStructure unknown {VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr};
	set.pNext = &unknown;
	Check(!DescriptorLayout(set), "unknown layout extensions are not equal to known inputs");
	VkPushConstantRange range {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
	VkDescriptorSetLayout fake_set = VK_NULL_HANDLE;
	VkPipelineLayoutCreateInfo layout {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	layout.setLayoutCount = 1;
	layout.pSetLayouts = &fake_set;
	layout.pushConstantRangeCount = 1;
	layout.pPushConstantRanges = &range;
	const auto lookup = [&](VkDescriptorSetLayout) { return original; };
	const auto layout_hash = Layout(layout, lookup);
	range.size = 32;
	Check(layout_hash && layout_hash != Layout(layout, lookup), "layout audit includes push constant ranges");
	Check(!Layout(layout, [](VkDescriptorSetLayout) { return std::optional<uint64_t> {}; }),
	      "an untracked descriptor layout stays unknown");
	uint32_t data = 64;
	VkSpecializationMapEntry entry {0, 0, sizeof(data)};
	VkSpecializationInfo spec {1, &entry, sizeof(data), &data};
	const auto spec_hash = Specialization(&spec);
	data = 32;
	Check(spec_hash && spec_hash != Specialization(&spec), "specialization audit includes values");
	data = 64;
	entry.constantID = 1;
	Check(spec_hash != Specialization(&spec), "specialization audit includes constant IDs");
	entry.offset = sizeof(data);
	Check(!Specialization(&spec), "invalid specialization ranges are rejected");
}

int main() {
	CheckPipelineInputFingerprints();
	const char* setting = std::getenv("KYTY_GENERIC_COMPUTE_VARIANT");
	const bool  on      = setting == nullptr || std::strcmp(setting, "0") != 0;
	IR::ConfigureRecompiler();
	if (!MapGuest()) {
		std::fprintf(stderr, "FAILED: the guest region could not be mapped\n");
		return 1;
	}
	CheckComputeQueueKeys();
	Generic(on);
	CheckHeapTableLayout();
	CheckStoredFormatLayout();
	TableOnHeap(on);
	if (g_failures != 0) {
		std::fprintf(stderr, "%d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("kyty_shim_generic_compute_variants%s: ok\n", on ? "" : "_off");
	return 0;
}
