#include "../src/Faults.hpp"
#include "TestVulkanDevice.h"
#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/gpuOperation.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/gpuBreadcrumbs.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "kernel/memory.h"
#include "prx/libkernel/include/Api.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace Libs::Graphics;
namespace Memory = Libs::LibKernel::Memory;

namespace {

constexpr uint64_t Block       = 0x10000;
constexpr uint64_t Mapped      = 3 * Block;
constexpr uint64_t WordOffset  = 0x50;
constexpr uint64_t OtherOffset = 0x800;
constexpr uint64_t CopyOffset  = Block;
constexpr uint32_t Stale       = 0x0badf00du;
constexpr uint32_t CpValue     = 0x00000040u;
constexpr uint32_t CpLive      = 0x00000077u;
constexpr uint32_t GpuValue    = 0x00000100u;
constexpr uint32_t CpuValue    = 0x13572468u;

void Require(bool passed, const char* description) {
	if (!passed) throw std::runtime_error(description);
}

template <typename Fn>
struct ScopeExit {
	Fn fn;
	~ScopeExit() { fn(); }
};

struct Tracking {
	bool     gpu_modified = false;
	bool     dirty        = false;
	uint32_t backing      = 0;
};

struct Probe {
	RenderContext& renderer;
	uint64_t       raw  = 0;
	uint64_t       page = 0;

	[[nodiscard]] uint64_t Word() const { return page + WordOffset; }
	GuestGpu&              Gpu() { return renderer.GetGpu(); }
	BufferCache&           Buffers() { return renderer.GetBufferCache(); }

	uint64_t GpuWrite(uint64_t address, uint32_t value) {
		uint64_t tick = 0;
		Gpu().SendCommandSync([&] {
			(void)Buffers().ObtainRange(address, sizeof(value), true, true);
			Buffers().FillBuffer(address, sizeof(value), value, false);
			tick = renderer.GetCommandScheduler().CurrentTick();
			renderer.GetCommandScheduler().Flush();
		});
		return tick;
	}

	void WaitTick(uint64_t tick) {
		auto&      scheduler = renderer.GetCommandScheduler();
		auto&      master    = scheduler.GetMasterSemaphore();
		const auto semaphore = master.Handle();
		const vk::SemaphoreWaitInfo info {.semaphoreCount = 1, .pSemaphores = &semaphore, .pValues = &tick};
		Require(scheduler.Graphics().device.waitSemaphores(info, 5'000'000'000) == vk::Result::eSuccess,
		        "the GPU write did not finish");
		Gpu().SendCommandSync([&] {
			master.Refresh();
			scheduler.WaitPriorityOperations(tick);
		});
	}

	Tracking State(uint64_t address) {
		Tracking state;
		Gpu().SendCommandSync([&] {
			state.gpu_modified = Buffers().IsRegionGpuModified(address, sizeof(uint32_t));
			state.dirty        = Buffers().HasGpuDirtyBytes(address, sizeof(uint32_t));
		});
		(void)Memory::TryReadBacking(address, &state.backing, sizeof(state.backing));
		return state;
	}

	uint32_t GpuView(uint64_t address) {
		const auto copy = page + CopyOffset;
		uint64_t   tick = 0;
		Gpu().SendCommandSync([&] {
			Buffers().CopyBuffer(copy, address, sizeof(uint32_t), false, false);
			tick = renderer.GetCommandScheduler().CurrentTick();
			renderer.GetCommandScheduler().Flush();
		});
		WaitTick(tick);
		Buffers().ReadMemory(copy, sizeof(uint32_t));
		uint32_t value = 0;
		Require(Memory::TryReadBacking(copy, &value, sizeof(value)), "could not read the GPU view copy");
		return value;
	}
};

void Report(const char* path, const char* step, uint32_t value, const Tracking& state) {
	std::printf("path=%s step=%s value=%#010x gpu_modified=%d dirty=%d backing=%#010x\n", path, step, value,
	            state.gpu_modified ? 1 : 0, state.dirty ? 1 : 0, state.backing);
}

void AheadDirectRead(Probe& probe) {
	const auto word = probe.Word();
	Require(!Memory::MayFaultOnGpuRead(word, sizeof(uint32_t)),
	        "the page was GPU-owned before its writer was registered");
	const auto ahead = *reinterpret_cast<const volatile uint32_t*>(word);
	Require(ahead == Stale, "the ahead read did not see the stale word");
	GuestReadLog log;
	log.Clear();
	const std::array<uint64_t, 2> loads {word, uint64_t {ShaderRecompiler::IR::NoFlatSlot} << 32u | ahead};
	log.RecordLoads(loads);
	const auto tick = probe.GpuWrite(word, GpuValue);
	bool       valid = true;
	probe.Gpu().SendCommandSync([&] { valid = log.StillValid(); });
	Report("ahead-direct", "before-gpu-done", ahead, probe.State(word));
	Require(!valid, "revalidation kept an ahead read of a word the GPU rewrote in the previous tick");
	probe.WaitTick(tick);
	probe.Gpu().SendCommandSync([&] { valid = log.StillValid(); });
	Report("ahead-direct", "after-gpu-done", ahead, probe.State(word));
	Require(!valid, "revalidation kept an ahead read of a word the GPU rewrote once the GPU finished");
}

void PendingWriteOverlay(Probe& probe) {
	const auto word        = probe.Word();
	auto       publication = std::make_shared<std::atomic_bool>(false);
	probe.Gpu().SendCommandSync([&] {
		GpuGuestWrite write {.address = word, .bytes = 2 * sizeof(uint32_t), .immediate = {CpValue, CpLive},
		                     .publication = publication, .known = true};
		PipelineCache::NoteAheadGuestWrite(1, write);
	});
	ScopeExit retire {[&] {
		publication->store(true, std::memory_order_release);
		probe.Gpu().SendCommandSync([] { PipelineCache::RetireAheadGuestWrites(0); });
	}};
	const auto tick = probe.GpuWrite(word, GpuValue);
	uint32_t   execute = 0;
	bool       served  = false;
	bool       kept    = true;
	bool       current = false;
	uint32_t   live       = 0;
	bool       served_live = false;
	probe.Gpu().SendCommandSync([&] {
		served      = PipelineCache::ReadExecuteGuestWord(word, execute);
		served_live = PipelineCache::ReadExecuteGuestWord(word + sizeof(uint32_t), live);
	});
	Report("pending-overlay", "execute-read", served ? execute : 0u, probe.State(word));
	Report("pending-overlay", "execute-read-live-word", served_live ? live : 0u, probe.State(word + sizeof(uint32_t)));
	Require(served_live && live == CpLive, "the execute walker read lost the CP bytes no GPU write replaced");
	probe.WaitTick(tick);
	probe.Buffers().ReadMemory(word, sizeof(uint32_t));
	const auto settled = probe.State(word);
	uint32_t   again   = 0;
	bool       served_again = false;
	probe.Gpu().SendCommandSync([&] {
		served_again = PipelineCache::ReadExecuteGuestWord(word, again);
		GuestReadLog cp;
		cp.Clear();
		const std::array<uint64_t, 2> cp_load {word, uint64_t {ShaderRecompiler::IR::NoFlatSlot} << 32u | CpValue};
		cp.RecordLoads(cp_load);
		kept = cp.StillValid();
		GuestReadLog gpu;
		gpu.Clear();
		const std::array<uint64_t, 2> gpu_load {word, uint64_t {ShaderRecompiler::IR::NoFlatSlot} << 32u | GpuValue};
		gpu.RecordLoads(gpu_load);
		current = gpu.StillValid();
	});
	Report("pending-overlay", "read-after-download", served_again ? again : 0u, settled);
	std::printf("path=pending-overlay revalidation keeps_cp_value=%d keeps_gpu_value=%d\n", kept ? 1 : 0,
	            current ? 1 : 0);
	Require(!settled.gpu_modified && !settled.dirty && settled.backing == GpuValue,
	        "the download did not hand the GPU write to the CPU");
	Require(!served || execute == GpuValue,
	        "the execute walker read served a pending CP write over a later GPU write of the same word");
	Require(!served_again || again == GpuValue,
	        "the execute walker read served a pending CP write over a downloaded later GPU write");
	Require(!kept, "revalidation kept the pending CP value of a word a later GPU write replaced");
	Require(current, "revalidation refused the value of the latest GPU write");
	Require(probe.GpuView(word) == GpuValue, "the GPU does not hold the later GPU write");
	const auto events = GpuBreadcrumbs::DescribeEventsNear(word, sizeof(uint32_t), 16);
	const auto loads  = GpuBreadcrumbs::DescribeWalkerLoads(8, nullptr, nullptr);
	std::printf("path=pending-overlay %s\n%s", events.c_str(), loads.c_str());
	if (!GpuBreadcrumbs::PerOperation()) {
		Require(events.ends_with("now=0:") && loads.empty(), "the trace recorded events while it is off");
		return;
	}
	Require(events.find(" C#") != std::string::npos && events.find(" W#") != std::string::npos &&
	            events.find(" R#") != std::string::npos,
	        "the trace did not list the CP write, the later GPU write and the bytes it replaced");
	Require(loads.find("path=pending-cp-write") != std::string::npos,
	        "the trace did not name the pending CP write that served the live word");
}

void SubtractThenUpload(Probe& probe, bool mirrored) {
	const char* path  = mirrored ? "subtract-mirrored" : "subtract-download";
	const auto  word  = probe.Word();
	uint32_t    read  = 0;
	if (mirrored) {
		probe.WaitTick(probe.GpuWrite(word, CpValue));
		bool learned = true;
		probe.Gpu().SendCommandSync([&] { learned = Memory::TryReadAroundGpuWrites(word, &read, sizeof(read)); });
		Require(!learned, "the first read around a GPU write had no mirror line to read");
	}
	const auto tick = probe.GpuWrite(word, GpuValue);
	probe.WaitTick(tick);
	if (mirrored) {
		bool around = false;
		for (int attempt = 0; attempt < 4 && !around; ++attempt) {
			uint64_t copied = 0;
			probe.Gpu().SendCommandSync([&] {
				around = Memory::TryReadAroundGpuWrites(word, &read, sizeof(read));
				copied = probe.renderer.GetCommandScheduler().CurrentTick();
				if (!around) probe.renderer.GetCommandScheduler().Flush();
			});
			if (!around) probe.WaitTick(copied);
		}
		Require(around, "the execute thread could not read the finished GPU write from its mirror line");
	} else {
		probe.Buffers().ReadMemory(word, sizeof(uint32_t));
		Require(Memory::TryReadBacking(word, &read, sizeof(read)), "could not read the downloaded word");
	}
	Report(path, "read", read, probe.State(word));
	Require(read == GpuValue, "the read did not return the GPU write");
	*reinterpret_cast<volatile uint32_t*>(probe.page + OtherOffset) = CpuValue;
	probe.Gpu().SendCommandSync([&] {
		(void)probe.Buffers().ObtainRange(probe.page, TRACKER_PAGE_SIZE, false);
		probe.renderer.GetCommandScheduler().Flush();
	});
	const auto view = probe.GpuView(word);
	Report(path, "after-upload", view, probe.State(word));
	Require(view == GpuValue, "an upload of the CPU page replaced the GPU write");
	uint32_t other = 0;
	Require(Memory::TryReadBacking(probe.page + OtherOffset, &other, sizeof(other)) && other == CpuValue,
	        "the CPU write next to the GPU word was lost");
}

void Run(GraphicContext& graphics, std::string_view mode) {
	RenderContext renderer(graphics);
	renderer.InitializeGpu(nullptr);
	Memory::InstallGpuResources(&renderer);
	KytyShim::InstallFaultChain();
	ScopeExit cleanup {[&] {
		renderer.GetGpu().WaitForIdle();
		KytyShim::RemoveFaultChain();
		Memory::InstallGpuResources(nullptr);
		renderer.ShutdownGpu();
	}};
	Require(renderer.GetGpu().Pipelined(), "the word order test requires KYTY_GPU_PIPELINE=1");
	void* guest = nullptr;
	Require(sceKernelMapFlexibleMemory(&guest, Mapped, 0x03, 0) == 0 && guest != nullptr,
	        "could not map guest memory");
	std::memset(guest, 0, Mapped);
	Probe probe {renderer};
	probe.raw  = reinterpret_cast<uint64_t>(guest);
	probe.page = (probe.raw + Block - 1) / Block * Block;
	ScopeExit unmap {[&] {
		renderer.GetGpu().WaitForIdle();
		renderer.UnmapMemory(probe.raw, Mapped);
		renderer.GetGpu().WaitForIdle();
		(void)sceKernelMunmap(probe.raw, Mapped);
	}};
	*reinterpret_cast<volatile uint32_t*>(probe.Word()) = Stale;
	if (mode == "ahead-direct") {
		AheadDirectRead(probe);
	} else if (mode == "pending-overlay" || mode == "breadcrumbs") {
		Require((mode == "breadcrumbs") == GpuBreadcrumbs::PerOperation(),
		        "the breadcrumbs mode runs with KYTY_GPU_BREADCRUMBS=1 and only then");
		PendingWriteOverlay(probe);
	} else if (mode == "subtract-mirrored") {
		SubtractThenUpload(probe, true);
	} else if (mode == "subtract-download") {
		SubtractThenUpload(probe, false);
	} else {
		throw std::runtime_error("unknown mode");
	}
}

}

extern "C" int RunKytyGpuWrittenWordOrderTest(const char* mode) {
	const std::string_view name = mode != nullptr ? mode : "";
	try {
		Common::InitializeThreads();
		Config::Initialize();
		Config::Load(Config::ConfigOptions {});
		KytyShimTests::TestVulkanDevice gpu;
		if (const auto* unavailable = gpu.Initialize(false, true, false, false, GpuBreadcrumbs::PerOperation())) {
			const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
			std::fprintf(stderr, "kyty_shim_gpu_written_word_order %s: %s, no usable Vulkan device (%s)\n",
			             mode, required ? "FAILED" : "skipped", unavailable);
			return required ? 1 : 77;
		}
		Require(gpu.graphics.CreateAllocator(), "could not create the Vulkan allocator");
		Run(gpu.graphics, name);
		std::printf("kyty_shim_gpu_written_word_order %s: ok\n", mode);
		return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "kyty_shim_gpu_written_word_order %s: FAILED: %s\n", mode, error.what());
		return 1;
	}
}
