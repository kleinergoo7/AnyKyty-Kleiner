#include "TestVulkanDevice.h"
#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "common/timer.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "kernel/memory.h"
#include "prx/libkernel/include/Api.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace Libs::Graphics;

namespace {

constexpr uint32_t WriteDataOpcode    = 0x37u;
constexpr uint32_t ReleaseMemOpcode   = 0x49u;
constexpr uint32_t WaitRegMem64Opcode = Pm4::IT_WAIT_REG_MEM_64;
constexpr uint32_t DmaDataOpcode      = 0x50u;
constexpr uint32_t PfpSyncMeOpcode    = 0x42u;
constexpr uint32_t IndirectBufOpcode  = 0x3fu;
constexpr uint64_t PageSize           = TRACKER_PAGE_SIZE;

void Require(bool passed, const char* description) {
	if (!passed) {
		throw std::runtime_error(description);
	}
}

template <typename Fn>
struct ScopeExit {
	Fn fn;
	~ScopeExit() { fn(); }
};

template <typename Pred>
bool WaitUntil(Pred&& pred, int timeout_ms) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	while (std::chrono::steady_clock::now() < deadline) {
		if (pred()) {
			return true;
		}
		std::this_thread::yield();
	}
	return pred();
}

void AppendWriteData32(std::vector<uint32_t>& cmd, uint64_t address, uint32_t value) {
	cmd.push_back(KYTY_PM4(5, WriteDataOpcode, 0));
	cmd.push_back((5u << 8u) | (1u << 20u));
	cmd.push_back(static_cast<uint32_t>(address & 0xfffffffcu));
	cmd.push_back(static_cast<uint32_t>(address >> 32u));
	cmd.push_back(value);
}

void AppendReleaseMem64(std::vector<uint32_t>& cmd, uint64_t address, uint64_t value) {
	cmd.push_back(KYTY_PM4(8, ReleaseMemOpcode, 0));
	cmd.push_back(0x28u | (5u << 8u));
	cmd.push_back(2u << 29u);
	cmd.push_back(static_cast<uint32_t>(address & 0xfffffff8u));
	cmd.push_back(static_cast<uint32_t>(address >> 32u));
	cmd.push_back(static_cast<uint32_t>(value));
	cmd.push_back(static_cast<uint32_t>(value >> 32u));
	cmd.push_back(0u);
}

void AppendWaitRegMem64Equal(std::vector<uint32_t>& cmd, uint64_t address, uint64_t reference) {
	cmd.push_back(KYTY_PM4(9, WaitRegMem64Opcode, 0));
	cmd.push_back(0x13u);
	cmd.push_back(static_cast<uint32_t>(address & 0xfffffff8u));
	cmd.push_back(static_cast<uint32_t>(address >> 32u));
	cmd.push_back(static_cast<uint32_t>(reference));
	cmd.push_back(static_cast<uint32_t>(reference >> 32u));
	cmd.push_back(UINT32_MAX);
	cmd.push_back(UINT32_MAX);
	cmd.push_back(0u);
}

void AppendDmaFill(std::vector<uint32_t>& cmd, uint64_t dst, uint32_t pattern, uint32_t bytes) {
	cmd.push_back(KYTY_PM4(7, DmaDataOpcode, 0));
	cmd.push_back((2u << 29u) | (0u << 20u));
	cmd.push_back(pattern);
	cmd.push_back(0u);
	cmd.push_back(static_cast<uint32_t>(dst));
	cmd.push_back(static_cast<uint32_t>(dst >> 32u));
	cmd.push_back(bytes & 0x3ffffffu);
}

void AppendDmaCopy(std::vector<uint32_t>& cmd, uint64_t dst, uint64_t src, uint32_t bytes) {
	cmd.push_back(KYTY_PM4(7, DmaDataOpcode, 0));
	cmd.push_back((0u << 29u) | (0u << 20u));
	cmd.push_back(static_cast<uint32_t>(src));
	cmd.push_back(static_cast<uint32_t>(src >> 32u));
	cmd.push_back(static_cast<uint32_t>(dst));
	cmd.push_back(static_cast<uint32_t>(dst >> 32u));
	cmd.push_back(bytes & 0x3ffffffu);
}

void AppendPfpSyncMe(std::vector<uint32_t>& cmd) {
	cmd.push_back(KYTY_PM4(2, PfpSyncMeOpcode, 0));
	cmd.push_back(0u);
}

void AppendIndirectBuffer(std::vector<uint32_t>& cmd, uint64_t address, uint32_t dwords) {
	cmd.push_back(KYTY_PM4(4, IndirectBufOpcode, 0));
	cmd.push_back(static_cast<uint32_t>(address & 0xfffffffcu));
	cmd.push_back(static_cast<uint32_t>(address >> 32u));
	cmd.push_back(dwords & 0xfffffu);
}

bool HasBlockedAddress(GuestGpu& gpu, uint64_t target_address) {
	std::array<GuestGpu::BlockedWait, 8> waits {};
	const auto                           count = gpu.BlockedWaits(waits.data(), waits.size());
	for (size_t i = 0; i < count; i++) {
		if (waits[i].address == target_address) {
			return true;
		}
	}
	return false;
}

bool WaitForBlockedAddress(GuestGpu& gpu, uint64_t target_address, int timeout_ms) {
	return WaitUntil([&] { return HasBlockedAddress(gpu, target_address); }, timeout_ms);
}

uint32_t ReadGuestU32(uint64_t address) {
	uint32_t value = 0;
	std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
	return value;
}

uint64_t ReadGuestU64(uint64_t address) {
	uint64_t value = 0;
	std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
	return value;
}

void WriteGuestU32(uint64_t address, uint32_t value) {
	std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(value));
}

void WriteGuestU64(uint64_t address, uint64_t value) {
	std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(value));
}

void StageGpuIb(RenderContext& renderer, uint64_t ib_src, uint64_t ib_dst,
                const std::vector<uint32_t>& ib_words, uint32_t compute_queue = 0) {
	auto&      gpu   = renderer.GetGpu();
	const auto bytes = static_cast<uint32_t>(ib_words.size() * sizeof(uint32_t));
	std::memcpy(reinterpret_cast<void*>(ib_src), ib_words.data(), bytes);
	gpu.SendCommandSync([&] {
		(void)renderer.GetBufferCache().ObtainBuffer(ib_dst, bytes, true);
	});
	std::vector<uint32_t> prep;
	AppendDmaCopy(prep, ib_dst, ib_src, bytes);
	AppendPfpSyncMe(prep);
	if (compute_queue == 0) {
		gpu.Submit(prep);
	} else {
		gpu.SubmitCompute(compute_queue, prep);
	}
	gpu.WaitForIdle();
	Require(renderer.GetBufferCache().IsRegionGpuModified(ib_dst, bytes),
	        "staged IB page is not GPU-modified");
}

void TestIndependentQueuesDoNotInheritFloor(RenderContext& renderer, uint64_t base_addr) {
	auto&      gpu         = renderer.GetGpu();
	const auto ib_src      = base_addr + 0x0000;
	const auto result_addr = base_addr + 0x0100;
	const auto comp_lbl    = base_addr + 0x0140;
	const auto stage_lbl   = base_addr + 0x0180;
	const auto probe_lbl   = base_addr + 0x01c0;
	const auto ib_page     = base_addr + 0x10000;

	WriteGuestU32(result_addr, 0u);
	WriteGuestU64(comp_lbl, 0ull);
	WriteGuestU64(stage_lbl, 0ull);
	WriteGuestU64(probe_lbl, 0ull);

	std::vector<uint32_t> ib_words;
	AppendWriteData32(ib_words, result_addr, 0x600D0001u);
	StageGpuIb(renderer, ib_src, ib_page, ib_words);

	std::binary_semaphore entered {0};
	std::atomic<bool>     gate_open {false};
	std::atomic<bool>     gate_exited {false};

	ScopeExit cleanup {[&] {
		WriteGuestU64(stage_lbl, 1ull);
		WriteGuestU64(probe_lbl, 1ull);
		gate_open.store(true, std::memory_order_release);
		gpu.WaitForIdle();
	}};

	gpu.SendCommand([&] {
		entered.release();
		while (!gate_open.load(std::memory_order_acquire)) {
			GuestGpu::RunUrgentCommandsWhileWaiting();
			std::this_thread::yield();
		}
		gate_exited.store(true, std::memory_order_release);
	});
	Require(entered.try_acquire_for(std::chrono::seconds(5)), "executor did not enter gate");

	std::vector<uint32_t> comp_cmd;
	AppendReleaseMem64(comp_cmd, comp_lbl, 0xC0C01111ull);
	AppendWaitRegMem64Equal(comp_cmd, comp_lbl, 0xC0C01111ull);
	AppendPfpSyncMe(comp_cmd);
	AppendWaitRegMem64Equal(comp_cmd, stage_lbl, 1ull);
	gpu.SubmitCompute(0x20, comp_cmd);

	Require(WaitForBlockedAddress(gpu, stage_lbl, 5000),
	        "compute queue did not raise its ordering floor before staging wait");

	std::vector<uint32_t> gfx_cmd;
	AppendIndirectBuffer(gfx_cmd, ib_page, static_cast<uint32_t>(ib_words.size()));
	AppendWaitRegMem64Equal(gfx_cmd, probe_lbl, 1ull);
	gpu.Submit(gfx_cmd);

	const bool gfx_completed_while_gated = WaitForBlockedAddress(gpu, probe_lbl, 1500);
	const bool gate_still_held           = !gate_exited.load(std::memory_order_acquire);

	WriteGuestU64(stage_lbl, 1ull);
	WriteGuestU64(probe_lbl, 1ull);
	gate_open.store(true, std::memory_order_release);
	gpu.WaitForIdle();

	Require(gfx_completed_while_gated && gate_still_held,
	        "graphics readback stalled on unrelated compute queue ordering floor");
	Require(ReadGuestU32(result_addr) == 0x600D0001u, "graphics IB result mismatch");
	Require(ReadGuestU64(comp_lbl) == 0xC0C01111ull, "compute RELEASE_MEM label mismatch");
}

void TestCrossQueueLabelWithoutOverlapSynchronizes(RenderContext& renderer, uint64_t base_addr) {
	auto&      gpu         = renderer.GetGpu();
	const auto ib_src      = base_addr + 0x0200;
	const auto result_addr = base_addr + 0x0280;
	const auto sync_lbl    = base_addr + 0x02c0;
	const auto stage_lbl   = base_addr + 0x0300;
	const auto probe_lbl   = base_addr + 0x0340;
	const auto ib_page     = base_addr + 0x20000;

	WriteGuestU32(result_addr, 0u);
	WriteGuestU64(sync_lbl, 0ull);
	WriteGuestU64(stage_lbl, 0ull);
	WriteGuestU64(probe_lbl, 0ull);

	std::vector<uint32_t> ib_words;
	AppendWriteData32(ib_words, result_addr, 0x1ABE1004u);
	StageGpuIb(renderer, ib_src, ib_page, ib_words);

	std::binary_semaphore entered {0};
	std::atomic<bool>     gate_open {false};
	std::atomic<bool>     producer_done {false};

	ScopeExit cleanup {[&] {
		WriteGuestU64(stage_lbl, 1ull);
		WriteGuestU64(probe_lbl, 1ull);
		gate_open.store(true, std::memory_order_release);
		gpu.WaitForIdle();
	}};

	gpu.SendCommand([&] {
		entered.release();
		while (!gate_open.load(std::memory_order_acquire)) {
			GuestGpu::RunUrgentCommandsWhileWaiting();
			std::this_thread::yield();
		}
		producer_done.store(true, std::memory_order_release);
	});
	Require(entered.try_acquire_for(std::chrono::seconds(5)), "label-sync executor did not enter gate");

	std::vector<uint32_t> comp_cmd;
	AppendReleaseMem64(comp_cmd, sync_lbl, 0x55AA66BBull);
	AppendWaitRegMem64Equal(comp_cmd, stage_lbl, 1ull);
	gpu.SubmitCompute(0x20, comp_cmd);

	Require(WaitForBlockedAddress(gpu, stage_lbl, 5000),
	        "compute queue did not emit RELEASE_MEM before staging wait");

	std::vector<uint32_t> gfx_cmd;
	AppendWaitRegMem64Equal(gfx_cmd, sync_lbl, 0x55AA66BBull);
	AppendIndirectBuffer(gfx_cmd, ib_page, static_cast<uint32_t>(ib_words.size()));
	AppendWaitRegMem64Equal(gfx_cmd, probe_lbl, 1ull);
	gpu.Submit(gfx_cmd);

	const bool bypassed_before_release = WaitForBlockedAddress(gpu, probe_lbl, 150);
	gate_open.store(true, std::memory_order_release);
	WriteGuestU64(stage_lbl, 1ull);
	const bool reached_after_release = WaitForBlockedAddress(gpu, probe_lbl, 5000);
	const bool saw_producer_done     = producer_done.load(std::memory_order_acquire);
	WriteGuestU64(probe_lbl, 1ull);
	gpu.WaitForIdle();

	Require(!bypassed_before_release,
	        "non-overlapping cross-queue label dependency was bypassed");
	Require(reached_after_release && saw_producer_done,
	        "non-overlapping cross-queue label dependency did not complete after producer retired");
	Require(ReadGuestU32(result_addr) == 0x1ABE1004u, "label-synced IB result mismatch");
	Require(ReadGuestU64(sync_lbl) == 0x55AA66BBull, "sync label value mismatch");
}

void TestCrossQueueOverlappingWriteSynchronizes(RenderContext& renderer, uint64_t base_addr) {
	auto&      gpu         = renderer.GetGpu();
	const auto ib_src_old  = base_addr + 0x0400;
	const auto ib_src_new  = base_addr + 0x0480;
	const auto result_addr = base_addr + 0x0500;
	const auto stage_lbl   = base_addr + 0x0540;
	const auto probe_lbl   = base_addr + 0x0580;
	const auto ib_page     = base_addr + 0x30000;

	WriteGuestU32(result_addr, 0u);
	WriteGuestU64(stage_lbl, 0ull);
	WriteGuestU64(probe_lbl, 0ull);

	std::vector<uint32_t> ib_old;
	AppendWriteData32(ib_old, result_addr, 0xDEAD0001u);
	std::vector<uint32_t> ib_new;
	AppendWriteData32(ib_new, result_addr, 0xBEEF0003u);
	const auto bytes = static_cast<uint32_t>(ib_new.size() * sizeof(uint32_t));
	std::memcpy(reinterpret_cast<void*>(ib_src_new), ib_new.data(), bytes);

	StageGpuIb(renderer, ib_src_old, ib_page, ib_old);

	std::binary_semaphore entered {0};
	std::atomic<bool>     gate_open {false};

	ScopeExit cleanup {[&] {
		WriteGuestU64(stage_lbl, 1ull);
		WriteGuestU64(probe_lbl, 1ull);
		gate_open.store(true, std::memory_order_release);
		gpu.WaitForIdle();
	}};

	gpu.SendCommand([&] {
		entered.release();
		while (!gate_open.load(std::memory_order_acquire)) {
			GuestGpu::RunUrgentCommandsWhileWaiting();
			std::this_thread::yield();
		}
	});
	Require(entered.try_acquire_for(std::chrono::seconds(5)), "overlap executor did not enter gate");

	std::vector<uint32_t> comp_cmd;
	AppendDmaCopy(comp_cmd, ib_page, ib_src_new, bytes);
	AppendWaitRegMem64Equal(comp_cmd, stage_lbl, 1ull);
	gpu.SubmitCompute(0x20, comp_cmd);

	Require(WaitForBlockedAddress(gpu, stage_lbl, 5000),
	        "compute queue did not emit overlapping DMA");

	std::vector<uint32_t> gfx_cmd;
	AppendIndirectBuffer(gfx_cmd, ib_page, static_cast<uint32_t>(ib_new.size()));
	AppendWaitRegMem64Equal(gfx_cmd, probe_lbl, 1ull);
	gpu.Submit(gfx_cmd);

	const bool bypassed = WaitForBlockedAddress(gpu, probe_lbl, 150);
	gate_open.store(true, std::memory_order_release);
	WriteGuestU64(stage_lbl, 1ull);
	const bool reached = WaitForBlockedAddress(gpu, probe_lbl, 5000);
	WriteGuestU64(probe_lbl, 1ull);
	gpu.WaitForIdle();

	Require(!bypassed, "cross-queue overlapping DMA write was bypassed");
	Require(reached, "cross-queue overlapping DMA readback did not complete");
	Require(ReadGuestU32(result_addr) == 0xBEEF0003u, "cross-queue overlapping write returned stale IB");
}

void TestTransitiveThreeQueueOrder(RenderContext& renderer, uint64_t base_addr) {
	auto&      gpu         = renderer.GetGpu();
	const auto ib_src      = base_addr + 0x0600;
	const auto result_addr = base_addr + 0x0680;
	const auto lbl_01      = base_addr + 0x06c0;
	const auto lbl_12      = base_addr + 0x0700;
	const auto stage1      = base_addr + 0x0740;
	const auto probe_lbl   = base_addr + 0x0780;
	const auto ib_page     = base_addr + 0x40000;

	WriteGuestU32(result_addr, 0u);
	WriteGuestU64(lbl_01, 0ull);
	WriteGuestU64(lbl_12, 0ull);
	WriteGuestU64(stage1, 0ull);
	WriteGuestU64(probe_lbl, 0ull);

	std::vector<uint32_t> ib_words;
	AppendWriteData32(ib_words, result_addr, 0x77A51711u);
	StageGpuIb(renderer, ib_src, ib_page, ib_words, 0x21);

	std::binary_semaphore entered {0};
	std::atomic<bool>     gate_open {false};

	ScopeExit cleanup {[&] {
		WriteGuestU64(stage1, 1ull);
		WriteGuestU64(probe_lbl, 1ull);
		gate_open.store(true, std::memory_order_release);
		gpu.WaitForIdle();
	}};

	gpu.SendCommand([&] {
		entered.release();
		while (!gate_open.load(std::memory_order_acquire)) {
			GuestGpu::RunUrgentCommandsWhileWaiting();
			std::this_thread::yield();
		}
	});
	Require(entered.try_acquire_for(std::chrono::seconds(5)), "transitive executor did not enter gate");

	std::vector<uint32_t> q0_cmd;
	AppendReleaseMem64(q0_cmd, lbl_01, 0x10102020ull);
	AppendWaitRegMem64Equal(q0_cmd, stage1, 1ull);
	gpu.Submit(q0_cmd);
	Require(WaitForBlockedAddress(gpu, stage1, 5000), "Q0 did not emit lbl_01");

	std::vector<uint32_t> q1_cmd;
	AppendWaitRegMem64Equal(q1_cmd, lbl_01, 0x10102020ull);
	AppendReleaseMem64(q1_cmd, lbl_12, 0x30304040ull);
	gpu.SubmitCompute(0x20, q1_cmd);

	std::vector<uint32_t> q2_cmd;
	AppendWaitRegMem64Equal(q2_cmd, lbl_12, 0x30304040ull);
	AppendIndirectBuffer(q2_cmd, ib_page, static_cast<uint32_t>(ib_words.size()));
	AppendWaitRegMem64Equal(q2_cmd, probe_lbl, 1ull);
	gpu.SubmitCompute(0x21, q2_cmd);

	const bool bypassed = WaitForBlockedAddress(gpu, probe_lbl, 150);
	gate_open.store(true, std::memory_order_release);
	WriteGuestU64(stage1, 1ull);
	const bool reached = WaitForBlockedAddress(gpu, probe_lbl, 5000);
	WriteGuestU64(probe_lbl, 1ull);
	gpu.WaitForIdle();

	Require(!bypassed, "Q0->Q1->Q2 transitive dependency was bypassed");
	Require(reached, "Q0->Q1->Q2 transitive readback did not complete");
	Require(ReadGuestU64(lbl_01) == 0x10102020ull, "Q0->Q1 label mismatch");
	Require(ReadGuestU64(lbl_12) == 0x30304040ull, "Q1->Q2 label mismatch");
	Require(ReadGuestU32(result_addr) == 0x77A51711u, "Q2 transitive IB result mismatch");
}

void TestQueueSwitchWhileSuspendedAndMultiProducers(RenderContext& renderer, uint64_t base_addr) {
	auto&      gpu         = renderer.GetGpu();
	const auto ib_src      = base_addr + 0x0800;
	const auto result_addr = base_addr + 0x0880;
	const auto q0_resume   = base_addr + 0x08c0;
	const auto c1_lbl      = base_addr + 0x0900;
	const auto c2_lbl      = base_addr + 0x0940;
	const auto c_stage     = base_addr + 0x0980;
	const auto probe_lbl   = base_addr + 0x09c0;
	const auto ib_page     = base_addr + 0x50000;

	WriteGuestU32(result_addr, 0u);
	WriteGuestU64(q0_resume, 0ull);
	WriteGuestU64(c1_lbl, 0ull);
	WriteGuestU64(c2_lbl, 0ull);
	WriteGuestU64(c_stage, 0ull);
	WriteGuestU64(probe_lbl, 0ull);

	std::vector<uint32_t> ib_words;
	AppendWriteData32(ib_words, result_addr, 0x5059E4D1u);
	StageGpuIb(renderer, ib_src, ib_page, ib_words);

	std::binary_semaphore entered {0};
	std::atomic<bool>     gate_open {false};
	std::atomic<bool>     gate_exited {false};

	ScopeExit cleanup {[&] {
		WriteGuestU64(q0_resume, 1ull);
		WriteGuestU64(c_stage, 1ull);
		WriteGuestU64(probe_lbl, 1ull);
		gate_open.store(true, std::memory_order_release);
		gpu.WaitForIdle();
	}};

	gpu.SendCommand([&] {
		entered.release();
		while (!gate_open.load(std::memory_order_acquire)) {
			GuestGpu::RunUrgentCommandsWhileWaiting();
			std::this_thread::yield();
		}
		gate_exited.store(true, std::memory_order_release);
	});
	Require(entered.try_acquire_for(std::chrono::seconds(5)), "switch executor did not enter gate");

	std::vector<uint32_t> q0_cmd;
	AppendWaitRegMem64Equal(q0_resume ? q0_cmd : q0_cmd, q0_resume, 1ull);
	AppendIndirectBuffer(q0_cmd, ib_page, static_cast<uint32_t>(ib_words.size()));
	AppendWaitRegMem64Equal(q0_cmd, probe_lbl, 1ull);
	gpu.Submit(q0_cmd);
	Require(WaitForBlockedAddress(gpu, q0_resume, 5000), "Q0 did not suspend on q0_resume");

	std::vector<uint32_t> c1_cmd;
	AppendReleaseMem64(c1_cmd, c1_lbl, 0xAA11ull);
	AppendPfpSyncMe(c1_cmd);
	gpu.SubmitCompute(0x20, c1_cmd);

	std::vector<uint32_t> c2_cmd;
	AppendReleaseMem64(c2_cmd, c2_lbl, 0xBB22ull);
	AppendPfpSyncMe(c2_cmd);
	AppendWaitRegMem64Equal(c2_cmd, c_stage, 1ull);
	gpu.SubmitCompute(0x21, c2_cmd);
	Require(WaitForBlockedAddress(gpu, c_stage, 5000), "compute producers did not raise floors");

	WriteGuestU64(q0_resume, 1ull);
	const bool q0_finished_while_gated = WaitForBlockedAddress(gpu, probe_lbl, 1500);
	const bool gate_still_held         = !gate_exited.load(std::memory_order_acquire);

	WriteGuestU64(c_stage, 1ull);
	WriteGuestU64(probe_lbl, 1ull);
	gate_open.store(true, std::memory_order_release);
	gpu.WaitForIdle();

	Require(q0_finished_while_gated && gate_still_held,
	        "suspended Q0 inherited compute queues ordering floors after queue switch");
	Require(ReadGuestU32(result_addr) == 0x5059E4D1u, "resumed Q0 IB result mismatch");
	Require(ReadGuestU64(c1_lbl) == 0xAA11ull && ReadGuestU64(c2_lbl) == 0xBB22ull,
	        "multiple compute producer labels mismatch");
}

void TestBoundaryRemapReuseAndOutsideSubmission(RenderContext& renderer, uint64_t base_addr) {
	auto&      gpu         = renderer.GetGpu();
	auto&      buffers     = renderer.GetBufferCache();
	const auto ib_src      = base_addr + 0x0a00;
	const auto result_addr = base_addr + 0x0a80;
	const auto stage_lbl   = base_addr + 0x0ac0;
	const auto probe_lbl   = base_addr + 0x0b00;
	const auto page_a      = base_addr + 0x60000;
	const auto cross_ib    = page_a + PageSize - 8u;

	WriteGuestU32(result_addr, 0u);
	WriteGuestU64(stage_lbl, 0ull);
	WriteGuestU64(probe_lbl, 0ull);

	std::vector<uint32_t> ib_words;
	AppendWriteData32(ib_words, result_addr, 0xB00D1234u);
	StageGpuIb(renderer, ib_src, cross_ib, ib_words);

	std::binary_semaphore entered {0};
	std::atomic<bool>     gate_open {false};

	ScopeExit cleanup {[&] {
		WriteGuestU64(stage_lbl, 1ull);
		WriteGuestU64(probe_lbl, 1ull);
		gate_open.store(true, std::memory_order_release);
		gpu.WaitForIdle();
	}};

	gpu.SendCommand([&] {
		entered.release();
		while (!gate_open.load(std::memory_order_acquire)) {
			GuestGpu::RunUrgentCommandsWhileWaiting();
			std::this_thread::yield();
		}
	});
	Require(entered.try_acquire_for(std::chrono::seconds(5)), "boundary executor did not enter gate");

	std::vector<uint32_t> comp_cmd;
	AppendDmaFill(comp_cmd, page_a + PageSize + 0x080u, 0x77778888u, 64u);
	AppendWaitRegMem64Equal(comp_cmd, stage_lbl, 1ull);
	gpu.SubmitCompute(0x20, comp_cmd);
	Require(WaitForBlockedAddress(gpu, stage_lbl, 5000), "compute partial overlap did not stage");

	std::vector<uint32_t> gfx_cmd;
	AppendIndirectBuffer(gfx_cmd, cross_ib, static_cast<uint32_t>(ib_words.size()));
	AppendWaitRegMem64Equal(gfx_cmd, probe_lbl, 1ull);
	gpu.Submit(gfx_cmd);

	const bool bypassed = WaitForBlockedAddress(gpu, probe_lbl, 150);
	gate_open.store(true, std::memory_order_release);
	WriteGuestU64(stage_lbl, 1ull);
	const bool reached = WaitForBlockedAddress(gpu, probe_lbl, 5000);
	WriteGuestU64(probe_lbl, 1ull);
	gpu.WaitForIdle();

	Require(!bypassed, "cross-page partial overlap from compute queue was bypassed");
	Require(reached, "cross-page partial overlap did not complete");
	Require(ReadGuestU32(result_addr) == 0xB00D1234u, "cross-page IB result mismatch");

	renderer.UnmapMemory(page_a, 2u * PageSize);
	std::vector<uint32_t> ib_remapped;
	AppendWriteData32(ib_remapped, result_addr, 0x99887766u);
	StageGpuIb(renderer, ib_src, page_a, ib_remapped);

	std::vector<uint32_t> reuse_cmd;
	AppendIndirectBuffer(reuse_cmd, page_a, static_cast<uint32_t>(ib_remapped.size()));
	gpu.Submit(reuse_cmd);
	gpu.WaitForIdle();
	Require(ReadGuestU32(result_addr) == 0x99887766u, "remapped/reused queue returned stale bytes");

	buffers.ReadMemory(page_a, 64u, false, false);
	Require(ReadGuestU32(result_addr) == 0x99887766u, "outside-submission readback failed");
}

void PrintBench(const char* name, std::vector<double> samples, int ok, int avoided, int retained, double wall_ms) {
	double total = 0.0;
	for (double v : samples) {
		total += v;
	}
	std::sort(samples.begin(), samples.end());
	auto pct = [&](double p) {
		return samples[static_cast<size_t>(p * static_cast<double>(samples.size() - 1))];
	};
	std::printf(
	    "BENCH %s count=%zu ok=%d avoided=%d retained=%d wall_ms=%.3f total_ms=%.3f median_ms=%.3f p95_ms=%.3f p99_ms=%.3f max_ms=%.3f\n",
	    name, samples.size(), ok, avoided, retained, wall_ms, total, pct(0.50), pct(0.95), pct(0.99), samples.back());
}

void RunBench(GraphicContext& graphics) {
	constexpr uint64_t GuestBytes = 0x100000;
	void*              guest      = nullptr;
	Require(sceKernelMapFlexibleMemory(&guest, GuestBytes, 0x03, 0) == 0 && guest != nullptr,
	        "could not map guest memory for C2 benchmark");
	std::memset(guest, 0, GuestBytes);
	const auto base_addr = reinterpret_cast<uint64_t>(guest);

	RenderContext renderer(graphics);
	renderer.InitializeGpu(nullptr);
	Libs::LibKernel::Memory::InstallGpuResources(&renderer);
	ScopeExit cleanup {[&] {
		renderer.GetGpu().WaitForIdle();
		renderer.UnmapMemory(base_addr, GuestBytes);
		Libs::LibKernel::Memory::InstallGpuResources(nullptr);
		renderer.ShutdownGpu();
		(void)sceKernelMunmap(base_addr, GuestBytes);
	}};

	auto& gpu = renderer.GetGpu();
	Require(gpu.Pipelined(), "benchmark requires KYTY_GPU_PIPELINE=1");

	constexpr int SlowMs = 10;

	{
		constexpr int       Iters       = 50;
		const auto          ib_src      = base_addr + 0x0000;
		const auto          result_addr = base_addr + 0x0100;
		const auto          comp_lbl    = base_addr + 0x0140;
		const auto          stage_lbl   = base_addr + 0x0180;
		const auto          probe_lbl   = base_addr + 0x01c0;
		const auto          ib_page     = base_addr + 0x10000;
		std::vector<double> samples;
		samples.reserve(Iters);
		int        ok      = 0;
		int        avoided = 0;
		const auto w0      = Common::SteadyNs();
		for (int it = 0; it < Iters; it++) {
			const uint32_t expected = 0xC2000000u + static_cast<uint32_t>(it);
			WriteGuestU32(result_addr, 0u);
			WriteGuestU64(comp_lbl, 0ull);
			WriteGuestU64(stage_lbl, 0ull);
			WriteGuestU64(probe_lbl, 0ull);
			std::vector<uint32_t> ib_words;
			AppendWriteData32(ib_words, result_addr, expected);
			StageGpuIb(renderer, ib_src, ib_page, ib_words);

			std::binary_semaphore entered {0};
			std::atomic<bool>     slow_done {false};
			gpu.SendCommand([&] {
				entered.release();
				const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(SlowMs);
				while (std::chrono::steady_clock::now() < end) {
					GuestGpu::RunUrgentCommandsWhileWaiting();
					std::this_thread::yield();
				}
				slow_done.store(true, std::memory_order_release);
			});
			Require(entered.try_acquire_for(std::chrono::seconds(5)), "bench gate failed");

			std::vector<uint32_t> comp_cmd;
			AppendReleaseMem64(comp_cmd, comp_lbl, static_cast<uint64_t>(it + 1));
			AppendWaitRegMem64Equal(comp_cmd, comp_lbl, static_cast<uint64_t>(it + 1));
			AppendPfpSyncMe(comp_cmd);
			AppendWaitRegMem64Equal(comp_cmd, stage_lbl, 1ull);
			gpu.SubmitCompute(0x20, comp_cmd);
			Require(WaitForBlockedAddress(gpu, stage_lbl, 5000), "bench stage failed");

			std::vector<uint32_t> gfx_cmd;
			AppendIndirectBuffer(gfx_cmd, ib_page, static_cast<uint32_t>(ib_words.size()));
			AppendWaitRegMem64Equal(gfx_cmd, probe_lbl, 1ull);

			const auto t0 = Common::SteadyNs();
			gpu.Submit(gfx_cmd);
			const bool reached = WaitForBlockedAddress(gpu, probe_lbl, 2000);
			const auto t1      = Common::SteadyNs();
			const bool before  = !slow_done.load(std::memory_order_acquire);

			WriteGuestU64(stage_lbl, 1ull);
			WriteGuestU64(probe_lbl, 1ull);
			gpu.WaitForIdle();
			if (reached && ReadGuestU32(result_addr) == expected) {
				ok++;
			}
			if (before) {
				avoided++;
			}
			samples.push_back(static_cast<double>(t1 - t0) / 1e6);
		}
		PrintBench("independent_queues", samples, ok, avoided, 0,
		           static_cast<double>(Common::SteadyNs() - w0) / 1e6);
	}

	{
		constexpr int       Iters       = 20;
		const auto          ib_src      = base_addr + 0x0200;
		const auto          result_addr = base_addr + 0x0280;
		const auto          sync_lbl    = base_addr + 0x02c0;
		const auto          stage_lbl   = base_addr + 0x0300;
		const auto          probe_lbl   = base_addr + 0x0340;
		const auto          ib_page     = base_addr + 0x20000;
		std::vector<double> samples;
		samples.reserve(Iters);
		int        ok       = 0;
		int        retained = 0;
		const auto w0       = Common::SteadyNs();
		for (int it = 0; it < Iters; it++) {
			const uint32_t expected = 0xC2100000u + static_cast<uint32_t>(it);
			WriteGuestU32(result_addr, 0u);
			WriteGuestU64(sync_lbl, 0ull);
			WriteGuestU64(stage_lbl, 0ull);
			WriteGuestU64(probe_lbl, 0ull);
			std::vector<uint32_t> ib_words;
			AppendWriteData32(ib_words, result_addr, expected);
			StageGpuIb(renderer, ib_src, ib_page, ib_words);

			std::binary_semaphore entered {0};
			std::atomic<bool>     slow_done {false};
			gpu.SendCommand([&] {
				entered.release();
				const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(SlowMs);
				while (std::chrono::steady_clock::now() < end) {
					GuestGpu::RunUrgentCommandsWhileWaiting();
					std::this_thread::yield();
				}
				slow_done.store(true, std::memory_order_release);
			});
			Require(entered.try_acquire_for(std::chrono::seconds(5)), "sync bench gate failed");

			std::vector<uint32_t> comp_cmd;
			AppendReleaseMem64(comp_cmd, sync_lbl, static_cast<uint64_t>(it + 10));
			AppendWaitRegMem64Equal(comp_cmd, stage_lbl, 1ull);
			gpu.SubmitCompute(0x20, comp_cmd);
			Require(WaitForBlockedAddress(gpu, stage_lbl, 5000), "sync bench stage failed");

			std::vector<uint32_t> gfx_cmd;
			AppendWaitRegMem64Equal(gfx_cmd, sync_lbl, static_cast<uint64_t>(it + 10));
			AppendIndirectBuffer(gfx_cmd, ib_page, static_cast<uint32_t>(ib_words.size()));
			AppendWaitRegMem64Equal(gfx_cmd, probe_lbl, 1ull);

			const auto t0 = Common::SteadyNs();
			gpu.Submit(gfx_cmd);
			const bool reached = WaitForBlockedAddress(gpu, probe_lbl, 2000);
			const auto t1      = Common::SteadyNs();
			const bool waited  = slow_done.load(std::memory_order_acquire);

			WriteGuestU64(stage_lbl, 1ull);
			WriteGuestU64(probe_lbl, 1ull);
			gpu.WaitForIdle();
			if (reached && ReadGuestU32(result_addr) == expected) {
				ok++;
			}
			if (waited) {
				retained++;
			}
			samples.push_back(static_cast<double>(t1 - t0) / 1e6);
		}
		PrintBench("required_cross_queue_sync", samples, ok, 0, retained,
		           static_cast<double>(Common::SteadyNs() - w0) / 1e6);
	}

	{
		constexpr int       Iters       = 30;
		const auto          ib_src      = base_addr + 0x0400;
		const auto          result_addr = base_addr + 0x0480;
		const auto          comp_lbl    = base_addr + 0x04c0;
		const auto          stage_lbl   = base_addr + 0x0500;
		const auto          probe_lbl   = base_addr + 0x0540;
		const auto          ib_page     = base_addr + 0x30000;
		std::vector<double> samples;
		samples.reserve(Iters);
		int        ok      = 0;
		int        avoided = 0;
		const auto w0      = Common::SteadyNs();
		for (int it = 0; it < Iters; it++) {
			const uint32_t expected = 0xC2200000u + static_cast<uint32_t>(it);
			WriteGuestU32(result_addr, 0u);
			WriteGuestU64(comp_lbl, 0ull);
			WriteGuestU64(stage_lbl, 0ull);
			WriteGuestU64(probe_lbl, 0ull);
			std::vector<uint32_t> ib_words;
			AppendWriteData32(ib_words, result_addr, expected);
			StageGpuIb(renderer, ib_src, ib_page, ib_words);

			std::binary_semaphore entered {0};
			std::atomic<bool>     slow_done {false};
			gpu.SendCommand([&] {
				entered.release();
				const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(SlowMs);
				while (std::chrono::steady_clock::now() < end) {
					GuestGpu::RunUrgentCommandsWhileWaiting();
					std::this_thread::yield();
				}
				slow_done.store(true, std::memory_order_release);
			});
			Require(entered.try_acquire_for(std::chrono::seconds(5)), "backlog bench gate failed");

			std::vector<uint32_t> comp_cmd;
			for (int k = 0; k < 32; k++) {
				AppendReleaseMem64(comp_cmd, comp_lbl, static_cast<uint64_t>(k + 1));
			}
			AppendPfpSyncMe(comp_cmd);
			AppendWaitRegMem64Equal(comp_cmd, stage_lbl, 1ull);
			gpu.SubmitCompute(0x20, comp_cmd);
			Require(WaitForBlockedAddress(gpu, stage_lbl, 5000), "backlog bench stage failed");

			std::vector<uint32_t> gfx_cmd;
			AppendIndirectBuffer(gfx_cmd, ib_page, static_cast<uint32_t>(ib_words.size()));
			AppendWaitRegMem64Equal(gfx_cmd, probe_lbl, 1ull);

			const auto t0 = Common::SteadyNs();
			gpu.Submit(gfx_cmd);
			const bool reached = WaitForBlockedAddress(gpu, probe_lbl, 2000);
			const auto t1      = Common::SteadyNs();
			const bool before  = !slow_done.load(std::memory_order_acquire);

			WriteGuestU64(stage_lbl, 1ull);
			WriteGuestU64(probe_lbl, 1ull);
			gpu.WaitForIdle();
			if (reached && ReadGuestU32(result_addr) == expected) {
				ok++;
			}
			if (before) {
				avoided++;
			}
			samples.push_back(static_cast<double>(t1 - t0) / 1e6);
		}
		PrintBench("high_backlog", samples, ok, avoided, 0,
		           static_cast<double>(Common::SteadyNs() - w0) / 1e6);
	}
}

void RunRegressionTests(GraphicContext& graphics) {
	constexpr uint64_t GuestBytes = 0x100000;
	void*              guest      = nullptr;
	Require(sceKernelMapFlexibleMemory(&guest, GuestBytes, 0x03, 0) == 0 && guest != nullptr,
	        "could not map guest memory for per-queue ordering floor test");
	std::memset(guest, 0, GuestBytes);
	const auto base_addr = reinterpret_cast<uint64_t>(guest);

	RenderContext renderer(graphics);
	renderer.InitializeGpu(nullptr);
	Libs::LibKernel::Memory::InstallGpuResources(&renderer);
	ScopeExit cleanup {[&] {
		renderer.GetGpu().WaitForIdle();
		renderer.UnmapMemory(base_addr, GuestBytes);
		Libs::LibKernel::Memory::InstallGpuResources(nullptr);
		renderer.ShutdownGpu();
		(void)sceKernelMunmap(base_addr, GuestBytes);
	}};

	Require(renderer.GetGpu().Pipelined(), "per-queue ordering floor test requires KYTY_GPU_PIPELINE=1");

	TestIndependentQueuesDoNotInheritFloor(renderer, base_addr);
	TestCrossQueueLabelWithoutOverlapSynchronizes(renderer, base_addr);
	TestCrossQueueOverlappingWriteSynchronizes(renderer, base_addr);
	TestTransitiveThreeQueueOrder(renderer, base_addr);
	TestQueueSwitchWhileSuspendedAndMultiProducers(renderer, base_addr);
	TestBoundaryRemapReuseAndOutsideSubmission(renderer, base_addr);
}

}

extern "C" int RunKytyPerQueueOrderingFloorsTest(bool bench) {
	try {
		Common::InitializeThreads();
		Config::Initialize();
		Config::Load(Config::ConfigOptions {});
		KytyShimTests::TestVulkanDevice gpu;
		if (const auto* unavailable = gpu.Initialize()) {
			const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
			std::fprintf(stderr, "kyty_shim_per_queue_ordering_floors: %s, no usable Vulkan device (%s)\n",
			             required ? "FAILED" : "skipped", unavailable);
			return required ? 1 : 77;
		}
		Require(gpu.graphics.CreateAllocator(), "could not create the Vulkan allocator");
		if (bench) {
			RunBench(gpu.graphics);
			return 0;
		}
		RunRegressionTests(gpu.graphics);
		std::printf("kyty_shim_per_queue_ordering_floors: ok\n");
		return 0;
	} catch (const std::exception& e) {
		std::fprintf(stderr, "kyty_shim_per_queue_ordering_floors: FAILED: %s\n", e.what());
		return 1;
	}
}
