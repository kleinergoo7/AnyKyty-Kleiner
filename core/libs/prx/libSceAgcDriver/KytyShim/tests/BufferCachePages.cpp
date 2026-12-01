#include "TestVulkanDevice.h"
#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/indirectWriteTables.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "kernel/memory.h"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#include "prx/libkernel/include/Api.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>

namespace Libs::Graphics {

struct BufferCacheTestAccess {
	static vk::BufferCopy Copy(BufferCache& cache, uint64_t address, uint64_t size, uint64_t staging_offset = 0) {
		return {cache.m_storage->Offset(address), staging_offset, size};
	}

	static std::array<uint64_t, 3> Count(BufferCache& cache, uint64_t address, uint64_t size,
	                                     uint64_t decoded_load_bytes, std::span<const vk::BufferCopy> primary,
	                                     std::span<const vk::BufferCopy> followers) {
		BufferCache::ReadbackCopyBytes bytes;
		cache.AccumulateReadbackCopies(bytes, address, size, decoded_load_bytes, primary, false);
		cache.AccumulateReadbackCopies(bytes, address, size, decoded_load_bytes, followers, true);
		return {bytes.requested, bytes.read_ahead, bytes.followers};
	}

	static bool Download(BufferCache& cache, uint64_t address, uint64_t size) {
		if (!cache.DownloadMemory<false>(address, size)) {
			return false;
		}
		cache.UnmarkGpuModified(address, size);
		return true;
	}

	static void ClearGpuRangeAndRelease(BufferCache& cache, uint64_t vaddr, uint64_t size, uint64_t page_begin,
	                                    uint64_t page_end) {
		if (cache.m_gpu_modified_ranges.Subtract(vaddr, size)) {
			cache.NoteGpuModifiedChange(vaddr, size, false);
		}
		cache.ReleaseReadback(vaddr, size, page_begin, page_end, 0, false);
	}
};

}

namespace {

using namespace Libs::Graphics;

constexpr uint64_t Page = TRACKER_PAGE_SIZE;
constexpr uint64_t Block = 0x10000;
constexpr uint64_t GuestBytes = 3 * Block;
constexpr int CpuReadWrite = 0x03;
constexpr uint32_t GameValue = 0x600dcafe;

uint64_t BlockAt(uint64_t address, uint32_t index) {
	return (address + Block - 1) / Block * Block + uint64_t {index} * Block;
}

const char* CheckReadbackCopyAttribution(BufferCache& buffers, uint64_t block) {
	const auto fault = block + Page - 4;
	const std::array<vk::BufferCopy, 3> primary {{
	    BufferCacheTestAccess::Copy(buffers, block + Page - 64, 64),
	    BufferCacheTestAccess::Copy(buffers, block + Page, 64),
	    BufferCacheTestAccess::Copy(buffers, block + 2 * Page, 17),
	}};
	const std::array<vk::BufferCopy, 1> followers {{
	    BufferCacheTestAccess::Copy(buffers, block + 3 * Page, 31),
	}};
	if (BufferCacheTestAccess::Count(buffers, fault, 1, 8, primary, followers) !=
	    std::array<uint64_t, 3> {128, 17, 31}) {
		return "a cross-page decoded load did not count both pages as requested";
	}
	if (BufferCacheTestAccess::Count(buffers, fault, 1, 0, primary, followers) !=
	    std::array<uint64_t, 3> {64, 81, 31}) {
		return "a page without a decoded load width did not count adjacent pages as read-ahead";
	}
	const std::array<vk::BufferCopy, 2> unaligned {{
	    BufferCacheTestAccess::Copy(buffers, block + 4 * Page, 7),
	    BufferCacheTestAccess::Copy(buffers, block + 4 * Page + 64, 7, 64),
	}};
	if (BufferCacheTestAccess::Count(buffers, block + 4 * Page, 7, 0, unaligned, {}) !=
	    std::array<uint64_t, 3> {14, 0, 0}) {
		return "unaligned copies counted staging padding instead of payload bytes";
	}
	if (BufferCacheTestAccess::Count(buffers, fault, 1, 8, {}, {}) !=
	    std::array<uint64_t, 3> {0, 0, 0}) {
		return "a request without a new copy counted transferred bytes";
	}
	return nullptr;
}

const char* CheckGpuPageLeftByWriteAround(BufferCache& buffers, uint64_t block) {
	const auto page = block + 3 * Page;
	(void)buffers.ObtainRange(page, sizeof(GameValue), true);
	if (!buffers.IsRegionGpuModified(page, Page)) {
		return "a written buffer range did not make its page GPU-dirty";
	}
	if (!buffers.WriteAroundGpuWrites(page, &GameValue, sizeof(GameValue))) {
		return "the game write was not served around the GPU write";
	}
	uint32_t memory = 0;
	if (!Libs::LibKernel::Memory::TryReadBacking(page, &memory, sizeof(memory)) || memory != GameValue) {
		return "the game write did not reach the guest memory";
	}
	if (buffers.IsRegionGpuModified(page, Page)) {
		return "a page without GPU bytes stayed GPU-dirty after WriteAroundGpuWrites";
	}
	return nullptr;
}

const char* CheckMarkAheadWaitsForIndirectWrites(RenderContext& renderer, BufferCache& buffers, uint64_t block) {
	(void)buffers.ObtainRange(block, Block, false, false);
	buffers.InvalidateFaultedPage(block + Page);
	auto& tables = renderer.GetIndirectWriteTables();
	tables.NotePendingWrites();
	buffers.InvalidateFaultedPage(block + 2 * Page);
	const bool marked_ahead = buffers.IsRegionCpuDirty(block + 3 * Page, Page);
	buffers.NoteGpuWrites(block + 3 * Page, Page);
	const bool noted = buffers.IsRegionGpuModified(block + 3 * Page, Page);
	if (tables.TakePendingWrites()) {
		buffers.EndIndirectWrites();
	}
	if (marked_ahead) {
		return "a write fault marked pages ahead while indirect GPU writes were pending";
	}
	if (!noted) {
		return "an indirect GPU write noted after a write fault was ignored";
	}
	const std::array<uint8_t, Page> zero {};
	if (!buffers.WriteAroundGpuWrites(block + 3 * Page, zero.data(), zero.size()) ||
	    buffers.IsRegionGpuModified(block + 3 * Page, Page)) {
		return "the indirect GPU write could not be cleared again";
	}
	return nullptr;
}

const char* CheckReplayedStoreReachesGpuCopy(BufferCache& buffers, uint64_t block) {
	namespace Memory = Libs::LibKernel::Memory;
	const auto     gpu_line = block;
	const auto     stored   = block + 256;
	const uint32_t stale    = 0;
	(void)buffers.ObtainRange(block, Block, false, false);
	if (buffers.IsRegionCpuDirty(block, Page)) {
		return "a buffer read did not leave the page of the replayed store clean";
	}
	buffers.NoteGpuWrites(gpu_line, 64);
	if (!buffers.IsRegionGpuModified(block, Page)) {
		return "a GPU write of one line did not leave its page GPU-dirty";
	}
	if (buffers.NoGpuBytesNow(gpu_line, 4)) {
		return "a GPU write of one line was not tracked as GPU bytes";
	}
	if (!buffers.NoGpuBytesNow(stored, 4)) {
		return "a GPU write of one line was tracked beyond that line";
	}
	if (!Memory::TryWriteBacking(stored, &GameValue, sizeof(GameValue))) {
		return "the replayed store could not reach the guest memory";
	}
	buffers.ApplyReplayedWrite(stored, sizeof(GameValue));
	if (!buffers.IsRegionGpuModified(block, Page) || buffers.NoGpuBytesNow(gpu_line, 4)) {
		return "applying a replayed store dropped the GPU bytes of its page";
	}
	if (!Memory::TryWriteBacking(stored, &stale, sizeof(stale))) {
		return "could not overwrite the guest copy of the replayed store";
	}
	buffers.NoteGpuWrites(stored, sizeof(GameValue));
	if (!BufferCacheTestAccess::Download(buffers, stored, sizeof(GameValue))) {
		return "the GPU copy of the replayed store could not be read back";
	}
	uint32_t memory = 0;
	if (!Memory::TryReadBacking(stored, &memory, sizeof(memory)) || memory != GameValue) {
		return "a replayed store did not reach the GPU copy of its page";
	}
	if (buffers.IsRegionGpuModified(block, Page)) {
		return "the page of the replayed store stayed GPU-dirty after its readback";
	}
	return nullptr;
}

const char* CompletionWriteReachesGpuCopy(RenderContext& renderer, BufferCache& buffers, uint64_t gpu_line, uint64_t label,
                                          uint64_t newer) {
	namespace Memory = Libs::LibKernel::Memory;
	std::array<uint32_t, 64> header {};
	for (uint32_t i = 0; i < header.size(); i++) {
		header[i] = GameValue + i;
	}
	const std::array<uint32_t, 64> stale {};
	buffers.NoteGpuWrites(gpu_line, 64);
	buffers.NoteGpuWrites(newer, sizeof(header));
	if (!buffers.IsRegionGpuModified(label, sizeof(header)) || !buffers.NoGpuBytesNow(label, sizeof(header))) {
		return "a GPU write of one line did not leave the page of the completed write GPU-dirty elsewhere";
	}
	renderer.WriteFromCompletion(reinterpret_cast<void*>(newer), header.data(), sizeof(header));
	if (renderer.HasReplayedWrites()) {
		return "a write the CPU completed over bytes the GPU wrote since was queued for the GPU copy";
	}
	renderer.WriteFromCompletion(reinterpret_cast<void*>(label), header.data(), sizeof(header));
	if (!buffers.IsRegionGpuModified(gpu_line, 64) || buffers.NoGpuBytesNow(gpu_line, 4)) {
		return "a write the CPU completed dropped the GPU bytes of its page";
	}
	(void)buffers.ObtainRange(label, sizeof(header), true);
	buffers.NoteGpuWrites(label, sizeof(header));
	if (!Memory::TryWriteBacking(label, stale.data(), sizeof(stale))) {
		return "could not overwrite the guest copy of the completed write";
	}
	if (!BufferCacheTestAccess::Download(buffers, label, sizeof(header))) {
		return "the GPU copy of the completed write could not be read back";
	}
	std::array<uint32_t, 64> memory {};
	if (!Memory::TryReadBacking(label, memory.data(), sizeof(memory)) || memory != header) {
		return "a write the CPU completed on a page the GPU wrote elsewhere did not reach the GPU copy before a command "
		       "that reads it";
	}
	if (renderer.HasReplayedWrites()) {
		return "a command that reads a completed write left it queued";
	}
	return nullptr;
}

const char* CheckCompletionWriteReachesGpuCopy(RenderContext& renderer, BufferCache& buffers, uint64_t block) {
	const auto page  = block + Page;
	const auto newer = block + 2 * Page;
	(void)buffers.ObtainRange(block, Block, false, false);
	const auto* failure = CompletionWriteReachesGpuCopy(renderer, buffers, page, page + 0x460, newer + 0x460);
	renderer.ApplyReplayedWrites();
	for (const auto written: {page, newer}) {
		if (buffers.IsRegionGpuModified(written, Page) && !BufferCacheTestAccess::Download(buffers, written, Page)) {
			return failure != nullptr ? failure : "a page the GPU wrote could not be read back";
		}
	}
	if (failure == nullptr && (buffers.IsRegionGpuModified(page, Page) || buffers.IsRegionGpuModified(newer, Page))) {
		return "the pages of the completed writes stayed GPU-dirty after their readback";
	}
	return failure;
}

enum class LaterGpuNote { BeforeQueued, ThenReadBack, ThenApplied };

const char* ReplayedStoreAcrossGpuNote(RenderContext& renderer, BufferCache& buffers, uint64_t page, LaterGpuNote order) {
	namespace Memory = Libs::LibKernel::Memory;
	const auto     stored = page + 0x460;
	const uint32_t older  = ~GameValue;
	const uint32_t stale  = 0;
	if (!Memory::TryWriteBacking(stored, &older, sizeof(older))) {
		return "could not write the guest copy before the replayed store";
	}
	buffers.InvalidateMemory(page, Page, false);
	(void)buffers.ObtainRange(page, 2 * BufferCache::CACHING_PAGESIZE, false, false);
	if (buffers.IsRegionCpuDirty(page, Page)) {
		return "a buffer read did not leave the page of the replayed store clean";
	}
	buffers.NoteGpuWrites(page, 64);
	if (!buffers.IsRegionGpuModified(stored, sizeof(GameValue)) || !buffers.NoGpuBytesNow(stored, sizeof(GameValue))) {
		return "a GPU write of one line did not leave the page of the replayed store GPU-dirty elsewhere";
	}
	if (order != LaterGpuNote::BeforeQueued) {
		buffers.NoteGpuWrites(page, Page);
	}
	if (!Memory::TryWriteBacking(stored, &GameValue, sizeof(GameValue))) {
		return "the replayed store could not reach the guest memory";
	}
	renderer.PublishReplayedWrite(stored, sizeof(GameValue));
	if (order == LaterGpuNote::BeforeQueued) {
		buffers.NoteGpuWrites(page, Page);
		if (renderer.HasReplayedWrites()) {
			return "a GPU write noted after a replayed store was queued left the store queued instead of copying it first";
		}
	} else if (order == LaterGpuNote::ThenReadBack) {
		if (!BufferCacheTestAccess::Download(buffers, page, Page)) {
			return "the page of the replayed store could not be read back";
		}
	} else {
		renderer.ApplyReplayedWrites();
	}
	uint32_t memory = 0;
	if (!Memory::TryReadBacking(stored, &memory, sizeof(memory)) || memory != GameValue) {
		return order == LaterGpuNote::ThenReadBack
		           ? "a readback of the page put the GPU copy back over a replayed store that a later GPU note covered"
		           : "applying a replayed store that a later GPU note covered read the page back over the store";
	}
	if (!Memory::TryWriteBacking(stored, &stale, sizeof(stale))) {
		return "could not overwrite the guest copy of the replayed store";
	}
	buffers.NoteGpuWrites(stored, sizeof(GameValue));
	if (!BufferCacheTestAccess::Download(buffers, stored, sizeof(GameValue))) {
		return "the GPU copy of the replayed store could not be read back";
	}
	if (!Memory::TryReadBacking(stored, &memory, sizeof(memory)) || memory != GameValue) {
		return "a replayed store that a later GPU note covered did not reach the GPU copy";
	}
	return nullptr;
}

const char* CheckReplayedStoreAcrossGpuNote(RenderContext& renderer, BufferCache& buffers, uint64_t page, LaterGpuNote order) {
	const auto* failure = ReplayedStoreAcrossGpuNote(renderer, buffers, page, order);
	if (buffers.IsRegionGpuModified(page, Page) && !BufferCacheTestAccess::Download(buffers, page, Page)) {
		return failure != nullptr ? failure : "the page of the replayed store could not be read back";
	}
	renderer.ApplyReplayedWrites();
	if (failure == nullptr && buffers.IsRegionGpuModified(page, Page)) {
		return "the page of the replayed store stayed GPU-dirty after its readback";
	}
	return failure;
}

const char* CheckMarkAheadStillMarks(BufferCache& buffers, uint64_t block) {
	buffers.InvalidateFaultedPage(block + Page);
	buffers.InvalidateFaultedPage(block + 2 * Page);
	if (!buffers.IsRegionCpuDirty(block + 3 * Page, Page) || !buffers.IsRegionCpuDirty(block + Block - Page, Page)) {
		return "a write fault after a CPU-dirty page no longer marked the rest of its block";
	}
	return nullptr;
}

const char* CheckMarkAheadStopsBeforeGpuDirtyPage(BufferCache& buffers, uint64_t block) {
	(void)buffers.ObtainRange(block, Block, false, false);
	if (buffers.IsRegionCpuDirty(block, Block)) {
		return "the third block did not start CPU-clean";
	}
	(void)buffers.ObtainRange(block + 5 * Page, 64, true);
	if (!buffers.IsRegionGpuModified(block + 5 * Page, Page)) {
		return "the fifth page was not marked GPU-dirty before write-fault mark-ahead";
	}
	buffers.InvalidateFaultedPage(block + Page);
	if (!buffers.IsRegionCpuDirty(block + Page, Page) || buffers.IsRegionCpuDirty(block + 2 * Page, Page)) {
		return "the first isolated write fault marked past its page";
	}
	buffers.InvalidateFaultedPage(block + 2 * Page);
	if (!buffers.IsRegionCpuDirty(block + 2 * Page, Page) || !buffers.IsRegionCpuDirty(block + 3 * Page, Page) ||
	    !buffers.IsRegionCpuDirty(block + 4 * Page, Page)) {
		return "a write fault in a GPU-dirty block did not mark the clean prefix ahead";
	}
	if (!buffers.IsRegionGpuModified(block + 5 * Page, Page)) {
		return "marking the clean prefix ahead cleared the GPU-dirty page";
	}
	if (buffers.IsRegionCpuDirty(block + 6 * Page, Block - 6 * Page)) {
		return "marking the clean prefix ahead crossed past the GPU-dirty page";
	}
	buffers.InvalidateFaultedPage(block + 6 * Page);
	if (!buffers.IsRegionCpuDirty(block + 6 * Page, Page) || buffers.IsRegionCpuDirty(block + 7 * Page, Page)) {
		return "a write fault directly after a GPU-dirty page marked ahead";
	}
	buffers.InvalidateFaultedPage(block + 7 * Page);
	if (!buffers.IsRegionCpuDirty(block + 8 * Page, Page) || !buffers.IsRegionCpuDirty(block + Block - Page, Page) ||
	    !buffers.IsRegionGpuModified(block + 5 * Page, Page)) {
		return "a write fault after a clean page trailing a GPU-dirty page did not mark the clean tail";
	}
	const std::array<uint8_t, Page> zero {};
	if (!buffers.WriteAroundGpuWrites(block + 5 * Page, zero.data(), zero.size()) ||
	    buffers.IsRegionGpuModified(block + 5 * Page, Page)) {
		return "the GPU-dirty blocker page could not be cleared";
	}
	return nullptr;
}

const char* CheckPartialReadbackCleansGpuLines(BufferCache& buffers, uint64_t block) {
	const auto page = block;
	(void)buffers.ObtainRange(page, 64, true);
	(void)buffers.ObtainRange(page + 128, 64, true);
	if (buffers.NoGpuBytesNow(page, 64) || buffers.NoGpuBytesNow(page + 128, 64)) {
		return "GPU-written lines on a page did not stay marked dirty";
	}
	BufferCacheTestAccess::ClearGpuRangeAndRelease(buffers, page, 64, page, page + Page);
	if (!buffers.NoGpuBytesNow(page, 64)) {
		return "a read back line on a partially dirty page kept its GPU line bit";
	}
	if (buffers.NoGpuBytesNow(page + 128, 64) || !buffers.IsRegionGpuModified(page, Page)) {
		return "clearing one GPU line cleared another dirty line on the same page";
	}
	BufferCacheTestAccess::ClearGpuRangeAndRelease(buffers, page + 128, 64, page, page + Page);
	if (!buffers.NoGpuBytesNow(page + 128, 64) || buffers.IsRegionGpuModified(page, Page)) {
		return "clearing the final GPU line left the page dirty";
	}
	return nullptr;
}

int Report(const char* failure) {
	if (failure == nullptr) {
		return 0;
	}
	std::fprintf(stderr, "kyty_shim_buffer_cache_pages: FAILED: %s\n", failure);
	return 1;
}

int CheckBufferCachePages(Libs::Graphics::GraphicContext& graphics, uint64_t address) {
	RenderContext renderer(graphics);
	CommandProcessor producer(renderer, 0);
	producer.Reset();
	auto& scheduler = renderer.GetCommandScheduler();
	auto& buffers = renderer.GetBufferCache();
	scheduler.Begin(producer.GetCtx(), producer.GetUcfg(), producer.GetShCtx());

	const auto first = BlockAt(address, 0);
	(void)buffers.ObtainRange(first, Block, false, false);
	int failures = Report(buffers.IsRegionCpuDirty(first, Block) ? "a buffer read did not leave its pages clean" : nullptr);
	if (failures == 0) {
		failures += Report(CheckReadbackCopyAttribution(buffers, first));
	}
	if (failures == 0) {
		failures += Report(CheckGpuPageLeftByWriteAround(buffers, first));
	}
	if (failures == 0) {
		failures += Report(CheckMarkAheadWaitsForIndirectWrites(renderer, buffers, BlockAt(address, 1)));
		failures += Report(CheckMarkAheadStillMarks(buffers, first));
		failures += Report(CheckMarkAheadStopsBeforeGpuDirtyPage(buffers, BlockAt(address, 2)));
	}
	if (failures == 0) {
		failures += Report(CheckReplayedStoreReachesGpuCopy(buffers, BlockAt(address, 2)));
	}
	if (failures == 0) {
		failures += Report(CheckCompletionWriteReachesGpuCopy(renderer, buffers, BlockAt(address, 2)));
	}
	if (failures == 0) {
		const auto block = BlockAt(address, 2);
		failures += Report(CheckReplayedStoreAcrossGpuNote(renderer, buffers, block + 4 * Page, LaterGpuNote::BeforeQueued));
		failures += Report(CheckReplayedStoreAcrossGpuNote(renderer, buffers, block + 5 * Page, LaterGpuNote::ThenReadBack));
		if (failures == 0) {
			failures += Report(CheckReplayedStoreAcrossGpuNote(renderer, buffers, block + 6 * Page, LaterGpuNote::ThenApplied));
		}
	}
	if (failures == 0) {
		failures += Report(CheckPartialReadbackCleansGpuLines(buffers, BlockAt(address, 2)));
	}
	const auto last = scheduler.CurrentTick();
	scheduler.Wait(last);
	scheduler.WaitPriorityOperations(last);
	(void)buffers.DropFreedRange(address, GuestBytes);
	return failures;
}


}

extern "C" int RunKytyBufferCachePagesTest() {
	Common::InitializeThreads();
	Config::Initialize();
	Config::Load(Config::ConfigOptions {});
	KytyShimTests::TestVulkanDevice gpu;
	if (const auto* unavailable = gpu.Initialize(false, true)) {
		const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
		std::fprintf(stderr, "kyty_shim_buffer_cache_pages: %s, no usable Vulkan device (%s)\n",
		             required ? "FAILED" : "skipped", unavailable);
		return required ? 1 : 77;
	}
	if (!gpu.graphics.CreateAllocator()) {
		std::fputs("kyty_shim_buffer_cache_pages: FAILED: could not create the allocator\n", stderr);
		return 1;
	}
	void* guest = nullptr;
	constexpr uint64_t Mapped = GuestBytes + Block;
	if (sceKernelMapFlexibleMemory(&guest, Mapped, CpuReadWrite, 0) != 0 || guest == nullptr) {
		std::fputs("kyty_shim_buffer_cache_pages: FAILED: could not map guest backing\n", stderr);
		return 1;
	}
	const auto address = reinterpret_cast<uint64_t>(guest);
	const auto failures = CheckBufferCachePages(gpu.graphics, BlockAt(address, 0));
	if (sceKernelMunmap(address, Mapped) != 0) {
		std::fputs("kyty_shim_buffer_cache_pages: FAILED: could not unmap guest backing\n", stderr);
		return 1;
	}
	if (failures != 0) {
		return 1;
	}
	std::puts("kyty_shim_buffer_cache_pages: ok");
	return 0;
}
