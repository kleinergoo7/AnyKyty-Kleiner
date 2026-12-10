#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDSCHEDULER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDSCHEDULER_H_

#include "common/common.h"
#include "common/threadSafety.h"
#include "common/uniqueFunction.h"
#include "graphics/host_gpu/renderer/dynamicState.h"
#include "graphics/host_gpu/renderer/hostCopyQueue.h"
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "graphics/host_gpu/renderer/render.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <span>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <source_location>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(ANYPS5_KYTY)
#include <deque>
#endif

namespace Libs::Graphics {

class FrameGpuTimer;

class CommandScheduler {
public:
	CommandScheduler(RenderContext& context, GraphicContext& graphics,
	                 bool deferred_recording = false, const char* name = "work");
	~CommandScheduler();
	KYTY_CLASS_NO_COPY(CommandScheduler);

	void           Begin(const HW::Context& registers, const HW::UserConfig& user_config,
	                     const HW::Shader& shaders);
	void           EndRendering() { m_command.EndRendering(); }
	void           RecordLabelWaitBarrier();
	[[nodiscard]] uint32_t MarkerSlot() const noexcept { return m_marker_slot; }
	void           Flush(std::source_location where = std::source_location::current());
	void           Flush(SubmitInfo& submit, std::source_location where = std::source_location::current());
	void           Finish(std::source_location where = std::source_location::current());
	void           TrimCommandPool();
	CommandBuffer& BeginCommand();
	uint64_t       Submit(SubmitInfo submit = {}, std::source_location where = std::source_location::current());
	void                      Shutdown();
	void                      Wait(uint64_t tick, std::source_location where = std::source_location::current());
	void                      PopPendingOperations();
	void                      DrainPriorityOperations();
	[[nodiscard]] bool        DrainPriorityOperationsUntil(std::chrono::steady_clock::time_point deadline);
	[[nodiscard]] uint64_t PendingGuestTick(uint64_t address, uint64_t size);
	[[nodiscard]] bool HasPendingGuestOperations(uint64_t address, uint64_t size);
	void               WaitPriorityOperations(uint64_t tick);
	struct GuestWriteFence {
		uint64_t id = 0;
		uint64_t tick = 0;
		uint64_t regular_tick = 0;
	};
	[[nodiscard]] GuestWriteFence PendingGuestWrites(uint64_t address, uint64_t size);
	void               WaitGuestWrites(uint64_t address, uint64_t size);
	void               WaitGuestWritesUpTo(uint64_t address, uint64_t size, uint64_t id);
	void DeferOperation(Common::UniqueFunction<void>&& operation, uint64_t address = 0,
	                    uint64_t size = UINT64_MAX);
	void DeferPriorityOperation(Common::UniqueFunction<void>&& operation, uint64_t address = 0,
	                            uint64_t size = UINT64_MAX);
	enum class LabelProducer : uint8_t { ReleaseMem, WriteData, DmaData };
	void DeferLabelWrite(Common::UniqueFunction<void>&& operation, uint64_t address, uint64_t size,
	                     uint64_t value, LabelProducer producer = LabelProducer::ReleaseMem,
	                     bool gpu_ordered = false);
	void DeferLabelWrite(Common::UniqueFunction<void>&& operation, uint64_t address,
	                     std::span<const uint32_t> words, LabelProducer producer);
	struct PendingLabel {
		uint64_t      tick;
		uint64_t      value;
		LabelProducer producer;
		bool          gpu_ordered = false;
	};
	[[nodiscard]] std::optional<PendingLabel> FindPendingLabel(uint64_t address, uint32_t size);
	[[nodiscard]] bool HasGpuOrderedLabels() const noexcept {
		return m_gpu_ordered_labels.load(std::memory_order_acquire) != 0;
	}
	void InvalidateGpuOrderedLabels(uint64_t address, uint64_t size);
	[[nodiscard]] uint64_t OldestPriorityTick();
	[[nodiscard]] bool PriorityOperationsPendingThrough(uint64_t tick);
	void DeferPriorityOperation(Common::UniqueFunction<void>&&                     operation,
	                            const std::vector<std::pair<uint64_t, uint64_t>>& ranges);
	void DeferHostOperation(Common::UniqueFunction<void>&& operation, bool priority = false);
#if defined(ANYPS5_KYTY)
	[[nodiscard]] uint64_t NewestPendingGuestOperation(uint64_t address, uint64_t size, uint64_t after);
	void DeferFlipCompletion(Common::UniqueFunction<void>&& complete);
#endif
	[[nodiscard]] bool HasPendingPriorityOperations();
	[[nodiscard]] static bool InDeferredOperation() noexcept;

	[[nodiscard]] bool Active() const noexcept { return m_command.m_registers != nullptr; }
	[[nodiscard]] bool Recording() const noexcept { return !m_command.IsInvalid(); }
	void                           CheckActive() const;
	CommandBuffer& Current() {
		EXIT_IF(m_command.IsInvalid());
		return m_command;
	}
	[[nodiscard]] uint64_t         CurrentTick() const noexcept { return m_master.CurrentTick(); }
	[[nodiscard]] bool             IsFree(uint64_t tick);
	[[nodiscard]] MasterSemaphore& GetMasterSemaphore() noexcept { return m_master; }
	[[nodiscard]] DynamicState&    GetDynamicState() noexcept { return m_dynamic_state; }
	[[nodiscard]] uint64_t SubmittedTick() const noexcept {
		return m_submitted_tick.load(std::memory_order_acquire);
	}
	[[nodiscard]] RenderContext&   Context() const noexcept { return m_context; }
	[[nodiscard]] GraphicContext&  Graphics() const noexcept { return m_graphics; }
	[[nodiscard]] HostCopyQueue* HostCopies() noexcept { return m_host_copies.get(); }
	void SetFrameTimer(FrameGpuTimer* timer) noexcept { m_frame_timer = timer; }
	using SubmitHook = void (*)(void* userdata, CommandBuffer& command, SubmitInfo& submit);
	void SetSubmitHook(SubmitHook hook, void* userdata) noexcept {
		m_submit_hook      = hook;
		m_submit_hook_data = userdata;
	}

	// Renderer-owned capture hook.  Called on the recording/GPU thread after
	// the regular submit hook and while the command buffer is still open, so a
	// capture adds its transfers to the submission that is already being built
	// and never starts a nested submission.  At most one service owns it.
	using FramePointHook = void (*)(void* userdata, CommandBuffer& command, SubmitInfo& submit);
	void SetFramePointHook(FramePointHook hook, void* userdata) noexcept {
		m_frame_point_hook      = hook;
		m_frame_point_hook_data = userdata;
	}

	// PM4-elimination counters (Amendment 6 milestone gate): process-wide,
	// always-on relaxed atomics measuring how much submit/draw/dispatch work
	// the native backend handles instead of the PM4 translation/replay path.
	// Submits are counted automatically in QueueSubmit (see .cpp); draws and
	// dispatches are counted by the Note* calls below, because the native
	// and frozen emit arms live in renderDraw/renderCompute/swapchain, which
	// this change does not own.  Exact wiring sites: docs/dev/experimental/
	// PM4_COUNTERS.md.  Counters are cumulative for the process lifetime.
	struct Pm4EliminationCounters {
		uint64_t pm4_submits       = 0;
		uint64_t native_submits    = 0;
		uint64_t pm4_draws         = 0;
		uint64_t native_draws      = 0;
		uint64_t pm4_dispatches    = 0;
		uint64_t native_dispatches = 0;
	};

	[[nodiscard]] static Pm4EliminationCounters Pm4EliminationSnapshot() noexcept;
	[[nodiscard]] Pm4EliminationCounters        Pm4Counters() const noexcept {
		return Pm4EliminationSnapshot();
	}

	// Called once per native-backend draw/dispatch/composite recorded into
	// this scheduler's current submission.  Native calls also mark the next
	// QueueSubmit on this scheduler as a native submit.
	void NoteNativeDraw(uint64_t count = 1) noexcept;
	void NotePm4Draw(uint64_t count = 1) noexcept;
	void NoteNativeDispatch(uint64_t count = 1) noexcept;
	void NotePm4Dispatch(uint64_t count = 1) noexcept;
	void NoteNativeComposite() noexcept;

private:
	friend struct VramBudgetTestAccess;
	void QueueOperation(Common::UniqueFunction<void>&& operation);
	void QueuePriorityOperation(Common::UniqueFunction<void>&& operation);
	Common::UniqueFunction<void> TrackGuestOperation(Common::UniqueFunction<void>&& operation,
	                                                 uint64_t address, uint64_t size,
	                                                 std::optional<uint64_t> label = std::nullopt,
	                                                 bool priority = false,
	                                                 LabelProducer producer = LabelProducer::ReleaseMem,
	                                                 std::span<const uint32_t> words = {},
	                                                 bool gpu_ordered = false);
	Common::UniqueFunction<void> TrackGuestOperation(Common::UniqueFunction<void>&&                     operation,
	                                                 const std::vector<std::pair<uint64_t, uint64_t>>& ranges);

	class CommandPool {
	public:
		CommandPool(GraphicContext& graphics, MasterSemaphore& master);
		~CommandPool();
		KYTY_CLASS_NO_COPY(CommandPool);

		void              TrimCompleted();
		vk::CommandBuffer Commit();
		[[nodiscard]] std::pair<vk::CommandBuffer, size_t> CommitDeferred();
		void                                               Retire(size_t index, uint64_t tick);

	private:
		static constexpr size_t GrowStep = 4;

		size_t Grow();
		size_t Acquire(uint64_t busy_until);
		friend struct VramBudgetTestAccess;

		GraphicContext&                m_graphics;
		MasterSemaphore&               m_master;
		vk::CommandPool                m_pool = nullptr;
		std::vector<vk::CommandBuffer> m_buffers;
		std::vector<uint64_t>          m_ticks;
		size_t                         m_hint = 0;
	};

	enum class OperationState { Open, Draining, Closed };

	struct PendingOperation {
		Common::UniqueFunction<void> callback;
		uint64_t                     tick = 0;
	};

	struct RecordedSubmit {
		SubmitInfo info;
		uint64_t   tick            = 0;
		uint64_t   host_copies     = 0;
		std::source_location where {};
	};

	void BeginNext();
	void RecordingThread();
	void SubmitRecorded(vk::CommandBuffer& buffer, size_t buffer_index,
	                    const RecordedSubmit& recorded);
	void QueueSubmit(vk::CommandBuffer buffer, SubmitInfo& submit, uint64_t tick, const std::source_location& where);
	enum class RecordStage : uint32_t { Commands, Replaying, HostCopies, Submitting };
	enum class SubmitStage : uint32_t { None, QueueLock, Submit, WaitGates };
	void        EnterRecord(RecordStage stage, uint64_t tick) noexcept;
	void        EnterSubmit(SubmitStage stage, uint64_t tick) noexcept;
	void        MaybeLogPm4Elimination() noexcept;
	static void WriteSnapshot(void* self, std::FILE* file);
	void PriorityOperationsThread(std::stop_token stop);
	void UpdateOldestPriorityTick() noexcept KYTY_REQUIRES(m_operation_mutex);
	void RunOperation(Common::UniqueFunction<void>&& operation);
#if defined(ANYPS5_KYTY)
	struct FlipCompletion {
		Common::UniqueFunction<void> complete;
		uint64_t                     submitted_tick = 0;
		uint64_t                     previous_tick  = 0;
	};
	void FlipCompletionThread(std::stop_token stop);
	void DrainFlipCompletions();
#endif

	MasterSemaphore              m_master;
	RenderContext&               m_context;
	GraphicContext&              m_graphics;
	CommandPool                  m_command_pool;
	const bool                   m_deferred;
	CommandChunkQueue            m_chunk_queue;
	CommandStream                m_stream;
	CommandBuffer                m_command;
	DynamicState                 m_dynamic_state;
	std::queue<PendingOperation> m_pending_operations KYTY_GUARDED_BY(m_operation_mutex);
	std::atomic<uint64_t>        m_pending_front_tick {UINT64_MAX};
	std::atomic<uint64_t>        m_submitted_tick {0};
	uint64_t                     m_label_barrier_tick = 0;
	uint64_t                     m_label_barrier_position = 0;
	std::atomic<uint32_t>        m_pending_skips {0};
	std::queue<PendingOperation> m_priority_operations KYTY_GUARDED_BY(m_operation_mutex);
	Common::AnnotatedMutex       m_operation_mutex;
	std::condition_variable      m_operation_available;
	std::jthread                 m_priority_thread;
	OperationState               m_operation_state KYTY_GUARDED_BY(m_operation_mutex) = OperationState::Open;
	uint64_t                     m_priority_active_tick KYTY_GUARDED_BY(m_operation_mutex) = 0;
	std::atomic<uint64_t>        m_oldest_priority_tick {UINT64_MAX};
	struct GuestWrite {
		uint64_t tick  = 0;
		uint64_t id    = 0;
		uint64_t begin = 0;
		uint64_t end   = 0;
		std::optional<uint64_t> label {};
		bool priority = false;
		LabelProducer producer = LabelProducer::ReleaseMem;
		std::span<const uint32_t> words {};
		bool gpu_ordered = false;
	};
	Common::AnnotatedMutex       m_guest_writes_mutex;
	std::condition_variable      m_guest_writes_changed;
	std::vector<GuestWrite>      m_guest_writes KYTY_GUARDED_BY(m_guest_writes_mutex);
	uint64_t                     m_next_guest_write KYTY_GUARDED_BY(m_guest_writes_mutex) = 0;
	uint32_t                     m_guest_writes_waiters KYTY_GUARDED_BY(m_guest_writes_mutex) = 0;
	std::atomic<size_t>          m_guest_write_count {0};
	std::unique_ptr<HostCopyQueue> m_host_copies;
	SubmitHook                     m_submit_hook      = nullptr;
	void*                          m_submit_hook_data = nullptr;
	FramePointHook                 m_frame_point_hook      = nullptr;
	void*                          m_frame_point_hook_data = nullptr;
	// Native ops noted since this scheduler's last counted submit; claimed
	// (exchanged for zero) by QueueSubmit.  See Pm4EliminationCounters.
	std::atomic<uint64_t>          m_pm4_native_ops_pending {0};
	FrameGpuTimer*                 m_frame_timer      = nullptr;
#if defined(ANYPS5_KYTY)
	Common::AnnotatedMutex      m_flip_mutex;
	std::condition_variable_any m_flip_changed;
	std::deque<FlipCompletion>  m_flip_completions KYTY_GUARDED_BY(m_flip_mutex);
	std::atomic<bool>           m_flips_pending {false};
	bool                        m_flip_running KYTY_GUARDED_BY(m_flip_mutex) = false;
	uint64_t                    m_last_flip_tick = 0;
	std::once_flag              m_flip_thread_once;
	std::jthread                m_flip_thread;
#endif
	std::string           m_snapshot_name;
	uint32_t              m_marker_slot = UINT32_MAX;
	std::atomic<uint32_t> m_record_stage {0};
	std::atomic<uint64_t> m_record_tick {0};
	std::atomic<uint64_t> m_record_since {0};
	std::atomic<uint32_t> m_submit_stage {0};
	std::atomic<uint64_t> m_submit_tick {0};
	std::atomic<uint64_t> m_submit_since {0};
	std::atomic<uint32_t> m_gpu_ordered_labels {0};
	std::jthread m_recording_thread;
};

}

#endif
