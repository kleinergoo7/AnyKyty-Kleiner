#ifndef KYTY_GRAPHICS_HOST_GPU_RENDERER_FRAME_GPU_TIMER_H_
#define KYTY_GRAPHICS_HOST_GPU_RENDERER_FRAME_GPU_TIMER_H_

#include "common/frameProfile.h"
#include "graphics/host_gpu/renderer/commandRecorder.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>

namespace Libs::Graphics {

struct GraphicContext;

class FrameGpuTimer final: public Common::FrameProfile::GpuTimer {
public:
	[[nodiscard]] static std::unique_ptr<FrameGpuTimer> Create(GraphicContext& graphics);
	~FrameGpuTimer() override;
	FrameGpuTimer(const FrameGpuTimer&)            = delete;
	FrameGpuTimer& operator=(const FrameGpuTimer&) = delete;

	void    OnBegin(const CommandRecorder& command);
	void    OnSubmit(const CommandRecorder& command);
	int32_t OnFlip(uint64_t ending_frame, uint32_t every);
	Result  Read(int32_t slot, double& milliseconds) override;

private:
	static constexpr uint32_t Slots = 8;
	static constexpr uint32_t Pairs = 64;

	enum SlotState : uint32_t { Free, Recording, Closed };

	struct Slot {
		std::atomic<uint32_t> state {Free};
		std::atomic<uint32_t> pairs {0};
	};

	FrameGpuTimer(vk::Device device, vk::QueryPool pool, uint64_t mask, double period_ms);
	void Close();

	vk::Device                m_device;
	vk::QueryPool             m_pool;
	uint64_t                  m_mask;
	double                    m_period_ms;
	std::array<Slot, Slots>   m_slots;
	int32_t                   m_active  = -1;
	uint32_t                  m_used    = 0;
	bool                      m_open    = false;
	bool                      m_closing = false;
	bool                      m_armed   = false;
};

}

#endif
