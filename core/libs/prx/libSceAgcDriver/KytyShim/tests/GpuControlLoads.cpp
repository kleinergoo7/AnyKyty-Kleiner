#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "graphics/shader/shaderCompiler.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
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

uint32_t g_counting_reads  = 0;
bool     g_execute_read_ok = false;
bool     g_direct_pages    = false;

IR::SrtWalkerPage CountingWalkerPage(uint64_t, bool, const uint8_t*& backing) {
	backing = nullptr;
	return g_direct_pages ? IR::SrtWalkerPage::Direct : IR::SrtWalkerPage::PerLoad;
}

bool CountingWalkerRead(uint64_t address, uint32_t& value, bool, const uint8_t*) {
	++g_counting_reads;
	if (!g_execute_read_ok || address != reinterpret_cast<uint64_t>(&g_guest.word)) return false;
	value = 9u;
	return true;
}

void AheadFaultShortCircuitsSubsequentProbes() {
	constexpr uint32_t MoveOne = 0x7e040281u;
	const auto plan = Translate({ShiftLane, LoadTarget[0], LoadTarget[1], WaitAll, MoveOne, StoreCount[0],
	                             StoreCount[1], EndProgram},
	                            0x55u);
	IR::SetSrtWalkerGuestMemory({&CountingWalkerPage, &CountingWalkerRead});
	g_counting_reads = 0;
	const auto walk  = Materialize(plan, Pointers::WordAndSharps, 7u, true, false);
	Check(!walk.ok, "an ahead walk whose descriptor load fails is refused");
	Check(g_counting_reads == 1u,
	      "subsequent SRT loads short-circuit after the first fault (count " + std::to_string(g_counting_reads) + ")");
}

Walk ExecuteWalk(const IR::ResourcePlan& plan, bool defer) {
	g_guest.word              = 7u;
	const auto word_address   = reinterpret_cast<uint64_t>(&g_guest.word);
	const auto sharps_address = reinterpret_cast<uint64_t>(&g_guest.sharps);
	const std::array<uint32_t, 16> user_data {static_cast<uint32_t>(word_address), static_cast<uint32_t>(word_address >> 32u),
	                                          static_cast<uint32_t>(sharps_address),
	                                          static_cast<uint32_t>(sharps_address >> 32u)};
	IR::SrtRuntime runtime {.user_data = user_data};
	runtime.defer_flat_loads = defer;
	Walk result;
	result.ok = IR::MaterializeResources(plan, runtime, result.snapshot, result.specialization);
	return result;
}

void ExecuteDefersFlatLoads() {
	const auto plan = Translate({ShiftLane, LoadCount[0], LoadCount[1], LoadTarget[0], LoadTarget[1], WaitAll, MoveCount,
	                             StoreCount[0], StoreCount[1], EndProgram},
	                            0x56u);
	const auto target = StorageSharp(TargetAddress, Records * 4u);
	g_guest.sharps[0] = target;
	IR::SetSrtWalkerGuestMemory({&CountingWalkerPage, &CountingWalkerRead});
	auto& deferred     = IR::SrtDeferredSlotsOfThread();
	g_execute_read_ok  = false;
	const auto direct  = ExecuteWalk(plan, false);
	Check(direct.ok, "on execute, a walk that does not defer materializes");
	Check(deferred.empty(), "on execute, a walk that does not defer records no deferred slot");
	const auto deferring = ExecuteWalk(plan, true);
	Check(deferring.ok, "on execute, a walk that defers its data words materializes");
	Check(deferred.size() == 1u, "on execute, an unreadable data word is deferred once (count " +
	                                 std::to_string(deferred.size()) + ")");
	if (deferred.size() != 1u) return;
	const auto [address, slot] = deferred.front();
	Check(address == reinterpret_cast<uint64_t>(&g_guest.word), "the deferred slot carries the address of the data word");
	Check(slot < direct.snapshot.flattened_srt.size() && direct.snapshot.flattened_srt[slot] == 7u,
	      "the deferred slot is the slot of the data word in the shader data");
	Check(slot < deferring.snapshot.flattened_srt.size() && deferring.snapshot.flattened_srt[slot] == 0u,
	      "on execute, a deferred data word is not read on the CPU");
	Check(Holds(deferring, TargetSlot(plan), target), "on execute, deferring a data word keeps the stored buffer");
	(void)ExecuteWalk(plan, true);
	Check(deferred.size() == 1u, "each walk on execute starts its own list of deferred slots");
	g_execute_read_ok = true;
	const auto readable = ExecuteWalk(plan, true);
	Check(readable.ok && deferred.empty(), "on execute, a data word read around GPU writes is not deferred");
	Check(readable.ok && slot < readable.snapshot.flattened_srt.size() && readable.snapshot.flattened_srt[slot] == 9u,
	      "on execute, a data word read around GPU writes reaches the shader data");
	g_execute_read_ok = false;
	(void)ExecuteWalk(plan, true);
	(void)ExecuteWalk(plan, false);
	Check(deferred.empty(), "a walk on execute that does not defer drops the slots of an earlier walk");
}

bool g_word_unknown = false;

bool PendingWord(uint64_t address, uint32_t& value, bool& unknown) {
	if (address != reinterpret_cast<uint64_t>(&g_guest.word)) return false;
	if (g_word_unknown) {
		unknown = true;
		return false;
	}
	value = 5u;
	return true;
}

Walk AheadWalk(const IR::ResourcePlan& plan, bool defer) {
	g_guest.word              = 7u;
	g_produced                = 0;
	const auto word_address   = reinterpret_cast<uint64_t>(&g_guest.word);
	const auto sharps_address = reinterpret_cast<uint64_t>(&g_guest.sharps);
	const std::array<uint32_t, 16> user_data {static_cast<uint32_t>(word_address), static_cast<uint32_t>(word_address >> 32u),
	                                          static_cast<uint32_t>(sharps_address),
	                                          static_cast<uint32_t>(sharps_address >> 32u)};
	IR::SrtRuntime runtime {.user_data = user_data};
	runtime.record_load      = RecordLoad;
	runtime.gpu_produced     = Produced;
	runtime.pending_write    = PendingWord;
	runtime.defer_flat_loads = defer;
	g_loads.clear();
	IR::SrtDeferredLoadsOfThread().clear();
	Walk result;
	result.ok    = IR::MaterializeResources(plan, runtime, result.snapshot, result.specialization);
	result.loads = g_loads;
	return result;
}

void AheadDefersFlatLoadsUnderUnknownWrites() {
	const auto plan = Translate({ShiftLane, LoadCount[0], LoadCount[1], LoadTarget[0], LoadTarget[1], WaitAll, MoveCount,
	                             StoreCount[0], StoreCount[1], EndProgram},
	                            0x57u);
	const auto target = StorageSharp(TargetAddress, Records * 4u);
	g_guest.sharps[0] = target;
	IR::SetSrtWalkerGuestMemory({&CountingWalkerPage, &CountingWalkerRead});
	g_direct_pages       = true;
	const auto& deferred = IR::SrtDeferredLoadsOfThread();
	g_word_unknown       = false;
	const auto known     = AheadWalk(plan, true);
	const auto* word     = WordLoad(known);
	const auto  slot     = word != nullptr ? word->flat_slot & ~IR::UnreadFlatSlotFlag : UINT32_MAX;
	Check(known.ok && deferred.empty(), "ahead, a data word under a known write is not deferred");
	Check(slot < known.snapshot.flattened_srt.size() && known.snapshot.flattened_srt[slot] == 5u,
	      "ahead, a data word under a known write takes the written value");
	g_word_unknown = true;
	Check(!AheadWalk(plan, false).ok, "ahead, a walk that does not defer is refused on a data word under an unknown write");
	const auto deferring = AheadWalk(plan, true);
	Check(deferring.ok, "ahead, a walk that defers its data words materializes under an unknown write");
	Check(deferred.size() == 1u && deferred.front() == reinterpret_cast<uint64_t>(&g_guest.word),
	      "ahead, the data word under an unknown write is deferred once (count " + std::to_string(deferred.size()) + ")");
	Check(slot < deferring.snapshot.flattened_srt.size() && deferring.snapshot.flattened_srt[slot] == 0u,
	      "ahead, a data word under an unknown write is not read on the CPU");
	Check(Holds(deferring, TargetSlot(plan), target), "ahead, deferring a data word keeps the stored buffer");
	g_word_unknown = false;
	g_direct_pages = false;
}

}

int main() {
	ControlAndData();
	ControlThroughLaneMask();
	WalkerCodePages();
	AheadFaultShortCircuitsSubsequentProbes();
	ExecuteDefersFlatLoads();
	AheadDefersFlatLoadsUnderUnknownWrites();
	if (g_failures != 0) {
		std::fprintf(stderr, "%d check(s) failed\n", g_failures);
		return 1;
	}
	std::printf("kyty_shim_gpu_control_loads: ok\n");
	return 0;
}
