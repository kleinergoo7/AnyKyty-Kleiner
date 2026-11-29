#ifndef KYTY_COMMON_FRAME_PROFILE_H_
#define KYTY_COMMON_FRAME_PROFILE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Common::FrameProfile {

enum class Stage : uint8_t {
	Other,
	Idle,
	Callback,
	Urgent,
	Dispatch,
	Draw,
	PipelineLookup,
	CompileWait,
	PrepareBindings,
	Tables,
	BindImages,
	BindBuffers,
	ImageHeap,
	Commit,
	DescriptorWrites,
	ResetBindings,
	Barriers,
	Flush,
	Submit,
	Replay,
	Wait,
	Mirror,
	Parse,
	Count
};

enum class Counter : uint8_t {
	Dispatches,
	Draws,
	DescriptorsWritten,
	TableSlotsResolved,
	PipelinesMissed,
	Waits,
	Submits,
	Callbacks,
	Count
};

enum class ThreadKind : uint8_t { Other, Guest, Execute, Resolve, Record, SubmitAhead, Mirror, Compile, Count };

inline constexpr size_t   StageCount   = static_cast<size_t>(Stage::Count);
inline constexpr size_t   CounterCount = static_cast<size_t>(Counter::Count);
inline constexpr size_t   KindCount    = static_cast<size_t>(ThreadKind::Count);
inline constexpr uint16_t NoNode       = 0xffffu;

[[nodiscard]] std::string_view StageName(Stage stage);
[[nodiscard]] std::string_view CounterName(Counter counter);
[[nodiscard]] std::string_view KindName(ThreadKind kind);
[[nodiscard]] ThreadKind       KindOfThreadName(std::string_view name);

namespace Detail {
extern std::atomic<bool> g_on;
uint16_t                 Enter(Stage stage) noexcept;
void                     Leave(uint16_t previous) noexcept;
void                     Add(Counter counter, uint64_t count) noexcept;
}

[[nodiscard]] inline bool On() noexcept {
	return Detail::g_on.load(std::memory_order_relaxed);
}

class Scope {
public:
	explicit Scope(Stage stage) noexcept {
		if (On()) [[unlikely]] {
			m_previous = Detail::Enter(stage);
		}
	}
	~Scope() {
		if (m_previous != NoNode) [[unlikely]] {
			Detail::Leave(m_previous);
		}
	}
	Scope(const Scope&)            = delete;
	Scope& operator=(const Scope&) = delete;

private:
	uint16_t m_previous = NoNode;
};

inline void Count(Counter counter, uint64_t count = 1) noexcept {
	if (On()) [[unlikely]] {
		Detail::Add(counter, count);
	}
}

class GpuTimer {
public:
	enum class Result { Pending, Ready, Lost };
	virtual ~GpuTimer() = default;
	virtual Result Read(int32_t slot, double& milliseconds) = 0;
};

void Configure();
bool Start(const std::string& directory, uint32_t gpu_every, uint32_t partial_ms);
void NameThread(const char* name) noexcept;
void Stop();

[[nodiscard]] uint32_t GpuEvery() noexcept;
[[nodiscard]] uint64_t OpenFrame() noexcept;
void                   SetGpuTimer(GpuTimer* timer) noexcept;
void                   EndFrame(int32_t gpu_slot) noexcept;

}

#define KYTY_FRAME_STAGE_CONCAT_IMPL(a, b) a##b
#define KYTY_FRAME_STAGE_CONCAT(a, b)      KYTY_FRAME_STAGE_CONCAT_IMPL(a, b)
#define KYTY_FRAME_STAGE(stage)                                                                    \
	const ::Common::FrameProfile::Scope KYTY_FRAME_STAGE_CONCAT(kyty_frame_stage_, __LINE__)(      \
	    ::Common::FrameProfile::Stage::stage)

#endif
