#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "graphics/shader/shaderCompiler.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <xbyak/xbyak.h>
#endif

namespace {

using namespace Libs::Graphics;
namespace Recompiler = Libs::Graphics::ShaderRecompiler;
namespace IR         = Recompiler::IR;

constexpr uint32_t ShiftLane      = 0x34020082u;
constexpr uint32_t LoadCount[]    = {0xf4000200u, 0xfa000000u};
constexpr uint32_t LoadTarget[]   = {0xf4080301u, 0xfa000000u};
constexpr uint32_t WaitAll        = 0xbf8c0000u;
constexpr uint32_t CountIsZero    = 0xbf068008u;
constexpr uint32_t SkipStore      = 0xbf850003u;
constexpr uint32_t MoveCount      = 0x7e040208u;
constexpr uint32_t StoreCount[]   = {0xe0701000u, 0x80030201u};
constexpr uint32_t EndProgram     = 0xbf810000u;
constexpr uint32_t Format32UInt   = 20;
constexpr uint32_t SwizzleXyzw    = 0xfacu;
constexpr uint64_t TargetAddress  = 0x200820000ull;
constexpr uint32_t Records        = 256u;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
	if (condition) return;
	std::fprintf(stderr, "FAILED: %s\n", what.c_str());
	g_failures++;
}

using Sharp = std::array<uint32_t, 4>;

constexpr Sharp StorageSharp(uint64_t address, uint32_t bytes) {
	return {static_cast<uint32_t>(address), static_cast<uint32_t>(address >> 32u), bytes,
	        SwizzleXyzw | (Format32UInt << 12u) | (1u << 24u) | (3u << 28u)};
}

struct alignas(64) GuestWords {
	uint32_t word = 0;
	uint32_t pad[15] {};
	Sharp    sharps[2] {};
};

GuestWords g_guest;
uint64_t   g_produced = 0;

struct Load {
	uint64_t address   = 0;
	uint32_t value     = 0;
	uint32_t flat_slot = 0;
};

std::vector<Load> g_loads;

void RecordLoad(void*, uint64_t address, uint32_t value, uint32_t flat_slot) {
	g_loads.push_back({address, value, flat_slot});
}

bool Produced(uint64_t address) {
	return address == g_produced;
}

IR::ResourcePlan Translate(const std::vector<uint32_t>& code, uint64_t hash) {
	ShaderComputeInputInfo info {};
	info.wave_size          = 64;
	info.host_subgroup_size = 64;
	info.threads_num[0]     = 64;
	info.threads_num[1]     = 1;
	info.threads_num[2]     = 1;
	info.thread_ids_num     = 1;
	const std::vector<uint32_t> user_data(16, 0u);
	Recompiler::CompileOptions  options;
	options.stage              = ShaderType::Compute;
	options.wave_size          = 64;
	options.shader_hash        = hash;
	options.dump_ir            = false;
	options.user_data          = user_data;
	options.input_info.compute = &info;
	const auto source          = Recompiler::PrepareShaderSource(code, options);
	auto       translated      = Recompiler::TranslateProgram(source.decoded, options);
	return IR::ExtractResourcePlan(translated.program);
}

struct Walk {
	bool                       ok = false;
	IR::ResourceSnapshot       snapshot;
	IR::ResourceSpecialization specialization;
	std::vector<Load>          loads;
};

enum class Pointers { WordAndSharps, SharpsOnly };

Walk Materialize(const IR::ResourcePlan& plan, Pointers pointers, uint32_t word, bool ahead, bool produced) {
	g_guest.word = word;
	g_produced   = produced ? reinterpret_cast<uint64_t>(&g_guest.word) : 0;
	g_loads.clear();
	const auto word_address   = reinterpret_cast<uint64_t>(&g_guest.word);
	const auto sharps_address = reinterpret_cast<uint64_t>(&g_guest.sharps);
	std::array<uint32_t, 16> user_data {};
	if (pointers == Pointers::WordAndSharps) {
		user_data = {static_cast<uint32_t>(word_address), static_cast<uint32_t>(word_address >> 32u),
		             static_cast<uint32_t>(sharps_address), static_cast<uint32_t>(sharps_address >> 32u)};
	} else {
		user_data = {static_cast<uint32_t>(sharps_address), static_cast<uint32_t>(sharps_address >> 32u)};
	}
	IR::SrtRuntime runtime {.user_data = user_data};
	if (ahead) {
		runtime.record_load  = RecordLoad;
		runtime.gpu_produced = Produced;
	}
	Walk result;
	result.ok    = IR::MaterializeResources(plan, runtime, result.snapshot, result.specialization);
	result.loads = g_loads;
	return result;
}

uint32_t TargetSlot(const IR::ResourcePlan& plan) {
	for (uint32_t i = 0; i < plan.info.buffers.size(); i++) {
		if (plan.info.buffers[i].written) return i;
	}
	return UINT32_MAX;
}

bool Holds(const Walk& walk, uint32_t slot, const Sharp& sharp) {
	if (slot >= walk.snapshot.buffers.size()) return false;
	const auto& value = walk.snapshot.buffers[slot];
	return value.dword_count == 4u && std::equal(sharp.begin(), sharp.end(), value.dwords.begin());
}

const Load* WordLoad(const Walk& walk) {
	const auto address = reinterpret_cast<uint64_t>(&g_guest.word);
	for (const auto& load: walk.loads) {
		if (load.address == address) return &load;
	}
	return nullptr;
}

void ControlAndData() {
	const auto plan = Translate({ShiftLane, LoadCount[0], LoadCount[1], LoadTarget[0], LoadTarget[1], WaitAll,
	                             CountIsZero, SkipStore, MoveCount, StoreCount[0], StoreCount[1], EndProgram},
	                            0x52u);
	const auto slot = TargetSlot(plan);
	Check(slot != UINT32_MAX, "the stored buffer is planned");
	Check(!plan.control_flow.empty(), "the branch on the count is part of the plan");
	if (slot == UINT32_MAX) return;
	const auto target  = StorageSharp(TargetAddress, Records * 4u);
	g_guest.sharps[0] = target;

	const auto taken = Materialize(plan, Pointers::WordAndSharps, 7u, false, false);
	Check(taken.ok, "a nonzero count materializes");
	Check(Holds(taken, slot, target), "a nonzero count binds the stored buffer");
	Check(std::ranges::find(taken.snapshot.flattened_srt, 7u) != taken.snapshot.flattened_srt.end(),
	      "a nonzero count reaches the shader data");

	const auto skipped = Materialize(plan, Pointers::WordAndSharps, 0u, false, false);
	Check(skipped.ok, "a zero count materializes");
	Check(!Holds(skipped, slot, target), "a zero count leaves the stored buffer out");

	const auto  read_ahead = Materialize(plan, Pointers::WordAndSharps, 0u, true, false);
	const auto* read       = WordLoad(read_ahead);
	Check(read_ahead.ok && read != nullptr, "ahead, a count the GPU does not produce is read");
	Check(read != nullptr && read->flat_slot == IR::NoFlatSlot,
	      "ahead, a count the GPU does not produce is checked as an exact value");
	Check(!Holds(read_ahead, slot, target), "ahead, a zero count the GPU does not produce leaves the buffer out");

	const auto  produced = Materialize(plan, Pointers::WordAndSharps, 0u, true, true);
	const auto* deferred = WordLoad(produced);
	Check(produced.ok, "ahead, a count the GPU produces materializes");
	Check(deferred != nullptr, "ahead, a count the GPU produces is recorded");
	if (deferred == nullptr) return;
	Check(deferred->flat_slot != IR::NoFlatSlot && deferred->flat_slot != IR::ZeroTestSlot &&
	          !IR::IsDescriptorSlot(deferred->flat_slot),
	      "ahead, a count the GPU produces is a word of the shader data, not a value to check");
	Check((deferred->flat_slot & IR::UnreadFlatSlotFlag) != 0,
	      "ahead, a count the GPU produces is recorded as a word the walk left unread");
	const auto flat_slot = deferred->flat_slot & ~IR::UnreadFlatSlotFlag;
	Check(flat_slot < produced.snapshot.flattened_srt.size() && flat_slot < taken.snapshot.flattened_srt.size() &&
	          taken.snapshot.flattened_srt[flat_slot] == 7u,
	      "the recorded word is the slot of the count in the shader data");
	Check(Holds(produced, slot, target), "ahead, a count the GPU produces binds the buffer of both branches");
	Check(produced.specialization == taken.specialization,
	      "the variant of both branches is the variant of the taken branch");
}

void ControlThroughLaneMask() {
	const auto plan = Translate({0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xbf8cc07fu, 0xf4200302u,
	                             0xfa000000u, 0xbf8cc07fu, 0xbf0d800cu, 0x858e80c1u, 0x7d8a0080u, 0x87ea6a0eu,
	                             0xbe90246au, 0xbf880002u, 0xe0702000u, 0x80020000u, EndProgram},
	                            0x53u);
	const auto slot = TargetSlot(plan);
	Check(slot != UINT32_MAX, "the stored buffer of the lane mask is planned");
	Check(!plan.control_flow.empty(), "the branch on the lanes of the mask is part of the plan");
	if (slot == UINT32_MAX) return;
	const auto target = StorageSharp(TargetAddress, Records * 4u);
	g_guest.sharps[0] = StorageSharp(reinterpret_cast<uint64_t>(&g_guest.word), 16u);
	g_guest.sharps[1] = target;

	const auto taken = Materialize(plan, Pointers::SharpsOnly, 0xffff0001u, false, false);
	Check(taken.ok, "a mask with its first bit set materializes");
	Check(Holds(taken, slot, target), "a mask with its first bit set binds the stored buffer");

	const auto skipped = Materialize(plan, Pointers::SharpsOnly, 0xffff0000u, false, false);
	Check(skipped.ok, "a mask with its first bit clear materializes");
	Check(!Holds(skipped, slot, target), "a mask with its first bit clear leaves the stored buffer out");

	const auto  read_ahead = Materialize(plan, Pointers::SharpsOnly, 0xffff0000u, true, false);
	const auto* read       = WordLoad(read_ahead);
	Check(read_ahead.ok && read != nullptr, "ahead, a mask the GPU does not produce is read");
	Check(read != nullptr && read->flat_slot == IR::NoFlatSlot,
	      "ahead, a mask the GPU does not produce is checked as an exact value");
	Check(!Holds(read_ahead, slot, target), "ahead, a mask with its first bit clear the GPU does not produce leaves the buffer out");

	const auto produced = Materialize(plan, Pointers::SharpsOnly, 0xffff0000u, true, true);
	Check(produced.ok, "ahead, a mask the GPU produces materializes");
	Check(WordLoad(produced) == nullptr, "ahead, a mask the GPU produces is left to the GPU, not checked on the CPU");
	Check(Holds(produced, slot, target), "ahead, a mask the GPU produces binds the buffer of both branches");
	Check(produced.specialization == taken.specialization,
	      "the variant of both branches of the lane mask is the variant of a mask with its first bit set");
}

uint64_t g_gpu_written = 0;

IR::SrtWalkerPage GuestPage(uint64_t, bool, const uint8_t*& backing) {
	backing = nullptr;
	return IR::SrtWalkerPage::PerLoad;
}

bool GuestRead(uint64_t address, uint32_t& value, bool, const uint8_t*) {
	if (address == g_gpu_written) return false;
	std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
	return true;
}

struct ExecuteWalk {
	Walk                                       walk;
	std::vector<std::pair<uint64_t, uint32_t>> deferred;
	std::vector<std::pair<uint64_t, uint32_t>> loads;
};

std::vector<uint64_t> g_execute_loads;

void RecordExecuteLoads(void*, std::span<const uint64_t> loads) {
	g_execute_loads.insert(g_execute_loads.end(), loads.begin(), loads.end());
}

ExecuteWalk MaterializeOnExecute(const IR::ResourcePlan& plan, uint32_t word, bool defer, bool produced = false,
                                 Pointers pointers = Pointers::WordAndSharps) {
	g_guest.word = word;
	g_produced   = produced ? reinterpret_cast<uint64_t>(&g_guest.word) : 0;
	const auto word_address   = reinterpret_cast<uint64_t>(&g_guest.word);
	const auto sharps_address = reinterpret_cast<uint64_t>(&g_guest.sharps);
	std::array<uint32_t, 16> user_data {static_cast<uint32_t>(sharps_address), static_cast<uint32_t>(sharps_address >> 32u)};
	if (pointers == Pointers::WordAndSharps) {
		user_data = {static_cast<uint32_t>(word_address), static_cast<uint32_t>(word_address >> 32u),
		             static_cast<uint32_t>(sharps_address), static_cast<uint32_t>(sharps_address >> 32u)};
	}
	IR::SrtDeferredLoadsOfThread().clear();
	g_execute_loads.clear();
	IR::SrtRuntime runtime {.user_data = user_data, .record_loads = RecordExecuteLoads};
	runtime.defer_flat_loads = defer;
	if (produced) runtime.gpu_produced = Produced;
	ExecuteWalk result;
	result.walk.ok      = IR::MaterializeResources(plan, runtime, result.walk.snapshot, result.walk.specialization);
	const auto& skipped = IR::SrtDeferredLoadsOfThread();
	for (size_t i = 0; i + 1 < g_execute_loads.size(); i += 2) {
		const auto slot = static_cast<uint32_t>(g_execute_loads[i + 1] >> 32u);
		result.loads.emplace_back(g_execute_loads[i], slot);
		if (std::ranges::find(skipped, g_execute_loads[i]) != skipped.end()) result.deferred.emplace_back(g_execute_loads[i], slot);
	}
	IR::SrtDeferredLoadsOfThread().clear();
	return result;
}

void ExecuteDefersGpuWrittenFlatWords() {
	IR::SetSrtWalkerGuestMemory({.page = GuestPage, .read = GuestRead});
	const auto word_address = reinterpret_cast<uint64_t>(&g_guest.word);
	const auto target       = StorageSharp(TargetAddress, Records * 4u);
	g_guest.sharps[0]       = target;

	const auto data = Translate({ShiftLane, LoadCount[0], LoadCount[1], LoadTarget[0], LoadTarget[1], WaitAll, MoveCount,
	                             StoreCount[0], StoreCount[1], EndProgram},
	                            0x55u);
	const auto slot = TargetSlot(data);
	Check(slot != UINT32_MAX, "the stored buffer of the data word is planned");
	if (slot == UINT32_MAX) return;

	g_gpu_written    = 0;
	const auto clean = MaterializeOnExecute(data, 7u, true);
	const auto word  = std::ranges::find(clean.walk.snapshot.flattened_srt, 7u);
	Check(clean.walk.ok && word != clean.walk.snapshot.flattened_srt.end(),
	      "on the execution thread, a data word the GPU did not write is read into the shader data");
	Check(clean.deferred.empty(), "on the execution thread, a data word the GPU did not write is not left to the GPU");
	if (word == clean.walk.snapshot.flattened_srt.end()) return;
	const auto flat_slot = static_cast<uint32_t>(word - clean.walk.snapshot.flattened_srt.begin());

	g_gpu_written    = word_address;
	const auto read  = MaterializeOnExecute(data, 7u, false);
	Check(read.walk.ok && read.walk.snapshot.flattened_srt[flat_slot] == 7u && read.deferred.empty(),
	      "without deferral, a data word the GPU wrote is loaded by the walker itself");

	const auto deferred = MaterializeOnExecute(data, 7u, true);
	Check(deferred.walk.ok, "on the execution thread, a data word the GPU wrote materializes");
	Check(deferred.walk.snapshot.flattened_srt[flat_slot] == 0u,
	      "on the execution thread, a data word the GPU wrote is not read on the CPU");
	Check(deferred.deferred.size() == 1u && deferred.deferred[0].first == word_address &&
	          deferred.deferred[0].second == flat_slot,
	      "on the execution thread, a data word the GPU wrote is left to a GPU copy into its slot");
	Check(Holds(deferred.walk, slot, target), "deferring the data word keeps the stored buffer bound");
	Check(deferred.walk.specialization == clean.walk.specialization, "deferring the data word keeps the variant");

	const auto control = Translate({ShiftLane, LoadCount[0], LoadCount[1], LoadTarget[0], LoadTarget[1], WaitAll,
	                                CountIsZero, SkipStore, MoveCount, StoreCount[0], StoreCount[1], EndProgram},
	                               0x56u);
	const auto control_slot = TargetSlot(control);
	Check(control_slot != UINT32_MAX, "the stored buffer of the branch word is planned");
	if (control_slot == UINT32_MAX) return;
	const auto branch = MaterializeOnExecute(control, 7u, true);
	Check(branch.walk.ok && branch.deferred.empty(),
	      "on the execution thread, a branch word is never deferred as a data word");
	Check(Holds(branch.walk, control_slot, target) &&
	          std::ranges::find(branch.walk.snapshot.flattened_srt, 7u) != branch.walk.snapshot.flattened_srt.end(),
	      "on the execution thread, a branch word the GPU did not produce is read exactly");
	g_gpu_written = 0;
	g_produced    = 0;
}

const std::pair<uint64_t, uint32_t>* LoadOf(const ExecuteWalk& walk, uint64_t address) {
	const auto found = std::ranges::find(walk.loads, address, &std::pair<uint64_t, uint32_t>::first);
	return found != walk.loads.end() ? &*found : nullptr;
}

void ExecuteLeavesGpuProducedBranchWordsToTheGpu() {
	IR::SetSrtWalkerGuestMemory({.page = GuestPage, .read = GuestRead});
	const auto word_address = reinterpret_cast<uint64_t>(&g_guest.word);
	const auto target       = StorageSharp(TargetAddress, Records * 4u);

	const auto control = Translate({ShiftLane, LoadCount[0], LoadCount[1], LoadTarget[0], LoadTarget[1], WaitAll,
	                                CountIsZero, SkipStore, MoveCount, StoreCount[0], StoreCount[1], EndProgram},
	                               0x57u);
	const auto slot = TargetSlot(control);
	Check(slot != UINT32_MAX, "the stored buffer of the produced branch word is planned");
	if (slot == UINT32_MAX) return;
	g_guest.sharps[0] = target;
	g_gpu_written     = word_address;

	const auto taken   = MaterializeOnExecute(control, 7u, true);
	const auto skipped = MaterializeOnExecute(control, 0u, true);
	const auto word    = std::ranges::find(taken.walk.snapshot.flattened_srt, 7u);
	Check(taken.walk.ok && Holds(taken.walk, slot, target) && word != taken.walk.snapshot.flattened_srt.end(),
	      "on the execution thread, a nonzero branch word read exactly binds the stored buffer");
	Check(skipped.walk.ok && !Holds(skipped.walk, slot, target),
	      "on the execution thread, a zero branch word read exactly leaves the stored buffer out");
	if (word == taken.walk.snapshot.flattened_srt.end()) return;
	const auto flat_slot = static_cast<uint32_t>(word - taken.walk.snapshot.flattened_srt.begin());

	const auto  produced = MaterializeOnExecute(control, 0u, true, true);
	const auto* load     = LoadOf(produced, word_address);
	Check(produced.walk.ok, "on the execution thread, a branch word the GPU produces materializes");
	Check(Holds(produced.walk, slot, target),
	      "on the execution thread, a branch word the GPU produces binds the buffer of both branches");
	Check(produced.walk.specialization == taken.walk.specialization,
	      "on the execution thread, leaving the branch word to the GPU keeps the variant of the taken branch");
	Check(load != nullptr && (load->second & IR::UnreadFlatSlotFlag) != 0 &&
	          (load->second & ~IR::UnreadFlatSlotFlag) == flat_slot,
	      "on the execution thread, a produced branch word that is also shader data is recorded as an unread word of its slot");
	Check(produced.walk.snapshot.flattened_srt[flat_slot] == 0u,
	      "on the execution thread, a produced branch word is not read on the CPU");
	Check(produced.deferred.empty(), "on the execution thread, a produced branch word is not a deferred data load");

	const auto mask = Translate({0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xbf8cc07fu, 0xf4200302u,
	                             0xfa000000u, 0xbf8cc07fu, 0xbf0d800cu, 0x858e80c1u, 0x7d8a0080u, 0x87ea6a0eu,
	                             0xbe90246au, 0xbf880002u, 0xe0702000u, 0x80020000u, EndProgram},
	                            0x58u);
	const auto mask_slot = TargetSlot(mask);
	Check(mask_slot != UINT32_MAX, "the stored buffer of the produced lane mask is planned");
	if (mask_slot == UINT32_MAX) return;
	g_guest.sharps[0] = StorageSharp(word_address, 16u);
	g_guest.sharps[1] = target;
	const auto mask_taken = MaterializeOnExecute(mask, 0xffff0001u, false, false, Pointers::SharpsOnly);
	const auto mask_clear = MaterializeOnExecute(mask, 0xffff0000u, false, false, Pointers::SharpsOnly);
	Check(mask_taken.walk.ok && Holds(mask_taken.walk, mask_slot, target),
	      "on the execution thread, a mask with its first bit set binds the stored buffer");
	Check(mask_clear.walk.ok && !Holds(mask_clear.walk, mask_slot, target),
	      "on the execution thread, a mask with its first bit clear read exactly leaves the stored buffer out");
	const auto mask_produced = MaterializeOnExecute(mask, 0xffff0000u, false, true, Pointers::SharpsOnly);
	Check(mask_produced.walk.ok && LoadOf(mask_produced, word_address) == nullptr,
	      "on the execution thread, a produced mask is left to the GPU, not read on the CPU");
	Check(Holds(mask_produced.walk, mask_slot, target),
	      "on the execution thread, a produced mask binds the buffer of both branches");
	Check(mask_produced.walk.specialization == mask_taken.walk.specialization,
	      "on the execution thread, leaving the mask to the GPU keeps the variant of the taken branch");
	g_gpu_written = 0;
	g_produced    = 0;
}

void WalkerCodePages() {
#if defined(_WIN32)
	const auto plan = Translate({ShiftLane, LoadCount[0], LoadCount[1], LoadTarget[0], LoadTarget[1], WaitAll,
	                             CountIsZero, SkipStore, MoveCount, StoreCount[0], StoreCount[1], EndProgram},
	                            0x54u);
	Check(plan.srt_code != nullptr, "the walker is compiled");
	if (plan.srt_code == nullptr) return;
	const auto*              code = plan.srt_code->getCode();
	MEMORY_BASIC_INFORMATION page {};
	Check(VirtualQuery(code, &page, sizeof(page)) == sizeof(page), "the walker code is mapped");
	Check(page.AllocationBase == code, "the walker code starts an allocation of its own, not a block of the C runtime heap");
	Check(page.State == MEM_COMMIT && page.Protect == PAGE_EXECUTE_READ, "the walker code is read and execute");
	Check(page.RegionSize >= plan.srt_code->getSize(), "every page of the walker code is read and execute");
	g_guest.sharps[0] = StorageSharp(TargetAddress, Records * 4u);
	Check(Materialize(plan, Pointers::WordAndSharps, 7u, false, false).ok, "the walker in its own pages runs");
#endif
}

}

int main() {
	ControlAndData();
	ControlThroughLaneMask();
	WalkerCodePages();
	ExecuteDefersGpuWrittenFlatWords();
	ExecuteLeavesGpuProducedBranchWordsToTheGpu();
	if (g_failures != 0) {
		std::fprintf(stderr, "%d check(s) failed\n", g_failures);
		return 1;
	}
	std::printf("kyty_shim_gpu_control_loads: ok\n");
	return 0;
}
