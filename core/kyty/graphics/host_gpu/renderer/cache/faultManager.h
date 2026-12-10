#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_FAULTMANAGER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_FAULTMANAGER_H_

#include "common/abi.h"
#include "common/uniqueFunction.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"

#include <array>
#include <cstdint>
#include <span>

namespace Libs::Graphics {

class BufferCache;

class FaultManager {
	static constexpr size_t MaxPendingFaults = 8;
	static constexpr uint32_t HackMarksPeriod = 32;

public:
	using PagesHandler = Common::UniqueFunction<void, std::span<const uint64_t>>;

	FaultManager(GraphicContext& graphics, CommandScheduler& scheduler, BufferCache& buffer_cache);
	~FaultManager();
	KYTY_CLASS_NO_COPY(FaultManager);

	[[nodiscard]] Buffer* GetFaultBuffer() noexcept { return &m_fault_buffer; }
	void                  PrepareFaultBuffer();
	void                  ProcessFaultBuffer();
	bool                  ProcessHackMarkBuffer() { return ProcessHackMarks(); }
	void                  ProcessWriteBuffer(PagesHandler&& handler);
	// S3: synchronous write-bitmap drain for the eviction path, mirroring
	// ProcessUseBuffer(before_eviction=true): flushes queued async write
	// scans, then dispatches and scans inline. Returns false when the drain
	// could not run now (inactive/deferred context, or an async scan is
	// still pending) or on bitmap-capacity overflow (remainder left queued
	// for the next drain); true when every extracted page was registered.
	bool                  ProcessWriteBufferBeforeEviction(PagesHandler&& handler);
	bool                  ProcessUseBuffer(PagesHandler&& handler, bool before_eviction);

private:
	struct Reader {
		Reader(GraphicContext& graphics, CommandScheduler& scheduler, size_t capacity);

		Buffer                                download;
		size_t                                area_size = 0;
		std::array<uint64_t, MaxPendingFaults> ticks {};
		uint32_t                              current = 0;
	};

	bool Process(Reader& reader, uint64_t bitmap_offset, PagesHandler&& handler, bool before_eviction = false);
	bool ProcessHackMarks();

	GraphicContext&         m_graphics;
	CommandScheduler&       m_scheduler;
	BufferCache&            m_buffer_cache;
	Buffer                  m_fault_buffer;
	Reader                  m_faults;
	Reader                  m_writes;
	Reader                  m_uses;
	Buffer                  m_marks_download;
	uint64_t                m_marks_tick      = 0;
	uint32_t                m_marks_countdown = 0;
	vk::DescriptorSetLayout m_fault_process_desc_layout     = nullptr;
	vk::Pipeline            m_fault_process_pipeline        = nullptr;
	vk::PipelineLayout      m_fault_process_pipeline_layout = nullptr;
	bool                    m_cleared                       = false;
};

}

#endif
