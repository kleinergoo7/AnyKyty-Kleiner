#ifndef KYTY_GRAPHICS_HOST_GPU_RENDERER_FRAME_GPU_TIMER_H_
#define KYTY_GRAPHICS_HOST_GPU_RENDERER_FRAME_GPU_TIMER_H_

#include "common/frameProfile.h"
#include "graphics/host_gpu/renderer/commandRecorder.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace Libs::Graphics {

struct GraphicContext;
class MasterSemaphore;

class FrameGpuTimer final: public Common::FrameProfile::GpuTimer {
public:
	using GpuOp = Common::FrameProfile::GpuOp;

	[[nodiscard]] static std::unique_ptr<FrameGpuTimer> Create(GraphicContext& graphics, MasterSemaphore& master);
	static void StampActive(const CommandRecorder& command, GpuOp op);
	~FrameGpuTimer() override;
	FrameGpuTimer(const FrameGpuTimer&)            = delete;
	FrameGpuTimer& operator=(const FrameGpuTimer&) = delete;

	void    OnBegin(const CommandRecorder& command);
	void    OnSubmit(const CommandRecorder& command);
	int32_t OnFlip(uint64_t ending_frame, uint32_t every);
	void    Stop();
	Result  Read(int32_t slot, Common::FrameProfile::GpuFrame& frame) override;
	void    Abandon(int32_t slot) override;
	void    Collect() override;

private:
	static constexpr uint32_t Records       = 16;
	static constexpr uint32_t BlockQueries  = 512;
	static constexpr uint32_t PoolQueries   = BlockQueries;
	static constexpr uint32_t BlocksPerPool = 1;
	static constexpr uint32_t MaxPools      = 512;

	enum RecordState : uint32_t { Free, Recording, Closed, Abandoned };

	struct Meta {
		uint64_t shader;
		uint32_t notes;
		GpuOp    op;
	};

	struct Note {
		uint64_t shader;
		GpuOp    op;
	};

	struct Record {
		std::atomic<uint32_t> state {Free};
		std::atomic<bool>     abandon {false};
		std::vector<uint32_t> blocks;
		std::vector<Meta>     metas;
		std::vector<Note>     notes;
		uint64_t              last_tick = 0;
		uint32_t              count    = 0;
		uint32_t              lost     = 0;
		bool                  detailed = false;
		bool                  full     = false;
	};

	FrameGpuTimer(vk::Device device, MasterSemaphore& master, uint64_t mask, double period_ms);
	void Stamp(const CommandRecorder& command, GpuOp op);
	bool Write(const CommandRecorder& command, GpuOp op, uint64_t shader);
	void Close();
	bool HasCompleted(const Record& record);
	bool Fetch(Record& record);
	void Release(Record& record);

	vk::Device                  m_device;
	MasterSemaphore&            m_master;
	uint64_t                    m_mask;
	double                      m_period_ms;
	std::mutex                  m_mutex;
	std::vector<vk::QueryPool>  m_pools;
	std::vector<uint32_t>       m_free_blocks;
	std::array<Record, Records> m_records;
	std::vector<uint64_t>       m_results;
	std::atomic<const void*>    m_identity {nullptr};
	std::atomic<bool>           m_stopped {false};
	int32_t                     m_active      = -1;
	bool                        m_open        = false;
	bool                        m_closing     = false;
	bool                        m_detail_next = false;
};

}

#endif
