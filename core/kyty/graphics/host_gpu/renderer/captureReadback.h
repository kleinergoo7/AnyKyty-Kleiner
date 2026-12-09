#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CAPTUREREADBACK_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CAPTUREREADBACK_H_

#include "common/common.h"
#include "graphics/host_gpu/regionDefinitions.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace Libs::Graphics {

class Buffer;
class BufferCache;
class CommandBuffer;
class CommandScheduler;
struct GraphicContext;
class TextureCache;
struct SubmitInfo;

// Renderer-owned, asynchronous capture of GPU-local watched guest ranges.
//
// A request is filed from any host thread and only records a guest address and
// a size.  The renderer's GPU/recording thread resolves the range, records the
// transfer in the submission that is already open at the next safe frame point
// (CommandScheduler's frame-point hook), and signals a private timeline
// semaphore.  The requester polls that semaphore with Poll(); no request ever
// holds submissions, submits work of its own, or touches Vulkan commands from a
// non-renderer thread.
//
// Image ranges are copied into their guest (tiled) layout, not into Vulkan's
// linear image layout.  The staging buffer is host visible; its bytes can be
// handed to the frame decoder unchanged.
class CaptureReadback final {
public:
	static constexpr size_t InvalidSlot = static_cast<size_t>(-1);

	enum class Status : uint8_t {
		Pending,
		Ready,
		// The range was readable, but only part of it belongs to the resolved
		// image (a watched range may be padded past the image footprint).
		Partial,
		Missing,
		Unsupported,
		TooLarge,
		Busy,
		Failed,
	};

	struct Result {
		Status               status = Status::Pending;
		uint64_t             address = 0;
		uint64_t             size    = 0;
		std::vector<uint8_t> bytes;
		std::string          detail;

		[[nodiscard]] bool Done() const noexcept { return status != Status::Pending; }
		[[nodiscard]] bool Succeeded() const noexcept {
			return status == Status::Ready || status == Status::Partial;
		}

	private:
		friend class CaptureReadback;
		size_t   slot          = InvalidSlot;
		uint64_t signal        = 0;
		uint64_t captured_size = 0;
		uint64_t slot_offset   = 0;
		bool     abandoned     = false;
	};

	using Ticket = std::shared_ptr<Result>;

	// Bounded hybrid pool.  Six count-image/producer ranges use the 4 MiB slots;
	// a 1920x1080 tiled loading target (0x870000) fits the single 9 MiB slot.
	// Total staging is 7 * 4 MiB + 9 MiB = 37 MiB, not an unbounded raise.
	static constexpr uint64_t SmallSlotBytes   = uint64_t {4} << 20u;
	static constexpr uint64_t LargeSlotBytes   = uint64_t {9} << 20u;
	static constexpr uint32_t SmallSlotCount   = 7;
	static constexpr uint32_t SlotCount         = SmallSlotCount + 1;
	static constexpr uint64_t MaxRequestBytes  = LargeSlotBytes;
	static constexpr uint64_t StagingPoolBytes = SmallSlotCount * SmallSlotBytes + LargeSlotBytes;
	static constexpr uint32_t MaxQueuedRequests = 64;

	CaptureReadback(GraphicContext& graphics, CommandScheduler& scheduler,
	                BufferCache& buffers, TextureCache& textures);
	~CaptureReadback();
	KYTY_CLASS_NO_COPY(CaptureReadback);

	// Called from the frame recorder's (non-GPU) thread.  Never blocks on the
	// GPU and never records a command itself.  The returned ticket is polled
	// by the caller with Poll().
	[[nodiscard]] Ticket Request(uint64_t address, uint64_t size);
	[[nodiscard]] std::vector<Ticket> RequestRanges(std::span<const GuestRange> ranges);

	// Returns true when the request reached a terminal state and fills
	// Result::bytes/detail.  The timeline semaphore is queried with
	// vkGetSemaphoreCounterValue; no queue wait and no command recording take
	// place on the polling thread.
	bool Poll(const Ticket& ticket);

	// Abandon a ticket whose requester will no longer read it.  Queued tickets
	// leave the queue immediately; recorded tickets keep their slot only until
	// the timeline signal has completed, then the GPU thread recycles it.
	void Cancel(const Ticket& ticket);

	// CommandScheduler frame-point hook.  Runs on the recording/GPU thread with
	// the submission's command buffer still open.
	void RecordFramePoint(CommandBuffer& command, SubmitInfo& submit);

	[[nodiscard]] uint64_t PendingRequests() const;
	[[nodiscard]] uint64_t StagingBytes() const;
	[[nodiscard]] static const char* StatusName(Status status) noexcept;

private:
	struct Slot {
		std::unique_ptr<Buffer> buffer;
		Ticket                  active;
		uint64_t                signal        = 0;
		uint64_t                captured_size = 0;
		uint64_t                slot_offset   = 0;
		bool                    reserved      = false;
	};

	bool RecordImage(Result& result, uint64_t address, uint64_t size);
	bool RecordBuffer(Result& result, uint64_t address, uint64_t size);
	void Complete(Result& result, Status status, std::string detail);
	[[nodiscard]] bool PollSignal(uint64_t signal);
	void               ReapLocked();
	void               ReleaseSlotLocked(Slot& slot);

	GraphicContext&   m_graphics;
	CommandScheduler& m_scheduler;
	BufferCache&      m_buffers;
	TextureCache&     m_textures;
	vk::Semaphore     m_semaphore = nullptr;

	mutable std::mutex    m_mutex;
	std::vector<Ticket>   m_queue;
	std::vector<Slot>     m_slots;
	uint64_t              m_next_signal = 1;
	uint64_t              m_staging_bytes = 0;
};

}

#endif
