#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_GPUBREADCRUMBS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_GPUBREADCRUMBS_H_

#include "common/logging/log.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fmt/format.h>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif

namespace Libs::Graphics {

struct GraphicContext;
class CommandRecorder;
class CommandScheduler;
struct ShaderModule;

namespace GpuBreadcrumbs {

[[nodiscard]] bool Requested();
[[nodiscard]] bool PerOperation();
[[nodiscard]] bool Available();

[[nodiscard]] uint32_t SubmissionSlot(const char* name);
void                   MarkSubmission(GraphicContext& graphics, const CommandRecorder& command, uint32_t slot, uint64_t tick);
[[nodiscard]] std::optional<uint64_t> StartedTick(uint32_t slot, uint64_t reference);

class OperationScope {
public:
	OperationScope(CommandScheduler& scheduler, const char* kind, uint64_t submit_id, const char* callback);
	~OperationScope();
	OperationScope(const OperationScope&) = delete;
	OperationScope& operator=(const OperationScope&) = delete;

	void BeginSegment();
	void EndSegment();

	CommandScheduler& scheduler;
	uint32_t id = 0;

private:
	const char* kind;
	uint64_t submit_id;
	const char* callback;
	OperationScope* outer;
};

void BeforeSubmit(CommandScheduler& scheduler);
void AfterBegin(CommandScheduler& scheduler);
void NoteProgram(const ShaderModule& module);
[[nodiscard]] bool NeedsBvhPaths(const ShaderModule& module);
void ReportDeviceLost(GraphicContext& graphics, vk::Result result, const char* call, const char* scheduler, uint64_t tick);
void Shutdown(GraphicContext& graphics);

constexpr size_t Capacity = 512;

enum class Kind : uint8_t { Draw, Dispatch, Submit, Present };

namespace Flag {
inline constexpr uint32_t Indexed          = 1u << 0;
inline constexpr uint32_t Indirect         = 1u << 1;
inline constexpr uint32_t Mesh             = 1u << 2;
inline constexpr uint32_t MeshTask         = 1u << 3;
inline constexpr uint32_t MeshAsCompute    = 1u << 4;
inline constexpr uint32_t LayerSplit       = 1u << 5;
inline constexpr uint32_t PixelShader      = 1u << 6;
inline constexpr uint32_t ComputePipeline  = 1u << 7;
inline constexpr uint32_t MeshCompute      = 1u << 8;
inline constexpr uint32_t PushDescriptors  = 1u << 9;
inline constexpr uint32_t ImageHeap        = 1u << 10;
inline constexpr uint32_t Readback         = 1u << 11;
inline constexpr uint32_t SignalOnly       = 1u << 12;
inline constexpr uint32_t AsyncCompute     = 1u << 13;
inline constexpr uint32_t ThreadDimensions = 1u << 14;
inline constexpr uint32_t Failed           = 1u << 15;
}

struct Entry {
	uint64_t    ms            = 0;
	uint64_t    submission    = 0;
	uint64_t    tick          = 0;
	uint64_t    shader[3]     = {};
	uint32_t    flags         = 0;
	uint32_t    dim[3]        = {};
	uint32_t    instances     = 0;
	uint32_t    vertices      = 0;
	uint32_t    indices       = 0;
	uint64_t    record_bytes  = 0;
	uint64_t    device_memory = 0;
	Kind        kind          = Kind::Draw;
	const char* tag           = "";
};

namespace Detail {

struct State {
	std::mutex                  mutex;
	std::array<Entry, Capacity> entries {};
	uint32_t                    head = 0;
	uint32_t                    count = 0;
	std::atomic<uint64_t>       next_submission {1};
};

inline State& Get() noexcept {
	static State* state = new State();
	return *state;
}

inline volatile std::sig_atomic_t g_signal_dump = 0;

inline void OnSigusr1(int) {
	g_signal_dump = 1;
}

inline uint64_t NowMs() noexcept {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

inline const char* KindName(Kind kind) noexcept {
	switch (kind) {
		case Kind::Draw: return "DRAW";
		case Kind::Dispatch: return "DISPATCH";
		case Kind::Submit: return "SUBMIT";
		case Kind::Present: return "PRESENT";
	}
	return "?";
}

inline std::string FormatSnapshot(std::string_view reason) {
	auto& state = Get();
	std::array<Entry, Capacity> entries {};
	uint32_t                    count = 0;
	uint32_t                    first = 0;
	{
		std::lock_guard lock(state.mutex);
		count = state.count;
		first = (state.head + Capacity - count) % Capacity;
		for (uint32_t i = 0; i < count; ++i) {
			entries[i] = state.entries[(first + i) % Capacity];
		}
	}

	std::string text;
	text.reserve(256 + static_cast<size_t>(count) * 192);
	fmt::format_to(std::back_inserter(text), "[gpu-breadcrumbs] {} ({} of {} entries)\n", reason,
	               count, Capacity);
	for (uint32_t i = 0; i < count; ++i) {
		const auto& e = entries[i];
		fmt::format_to(std::back_inserter(text),
		               "[gpu-breadcrumbs] {:>2} {:>10} ms sub={:<6} tick={:<8} {:<8} {:<12} "
		               "flags=0x{:08x} dim={}x{}x{} inst={} vert={} idx={} rec={} mem={} "
		               "sh={:016x}/{:016x}/{:016x}\n",
		               i, e.ms, e.submission, e.tick, KindName(e.kind), e.tag, e.flags, e.dim[0],
		               e.dim[1], e.dim[2], e.instances, e.vertices, e.indices, e.record_bytes,
		               e.device_memory, e.shader[0], e.shader[1], e.shader[2]);
	}
	return text;
}

inline void WriteSnapshotFile(const std::string& path, const std::string& text) {
	const std::string temp = path + ".tmp";
	std::FILE*        file = std::fopen(temp.c_str(), "wb");
	if (file == nullptr) {
		return;
	}
	const bool written = text.empty() || std::fwrite(text.data(), 1, text.size(), file) == text.size();
	std::fflush(file);
#if defined(__unix__) || defined(__APPLE__)
	if (written) {
		::fsync(::fileno(file));
	}
#endif
	if (std::fclose(file) != 0 || !written) {
		return;
	}
	std::rename(temp.c_str(), path.c_str());
}

inline void StartPeriodicWriter() noexcept {
	static const bool started = [] {
		const char* value = std::getenv("KYTY_GPU_BREADCRUMBS_FILE");
		std::string path  = value != nullptr && *value != '\0' ? value : "gpu-breadcrumbs.txt";
#if defined(SIGUSR1)
		std::signal(SIGUSR1, &OnSigusr1);
#endif
		std::thread([path = std::move(path)]() noexcept {
			for (;;) {
				std::this_thread::sleep_for(std::chrono::seconds(2));
				const bool signalled = g_signal_dump != 0;
				g_signal_dump = 0;
				WriteSnapshotFile(path, FormatSnapshot(signalled ? "SIGUSR1" : "periodic"));
				if (signalled) {
					break;
				}
			}
		}).detach();
		return true;
	}();
	(void)started;
}

}

inline bool Enabled() noexcept {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_GPU_BREADCRUMBS");
		return value != nullptr && std::string_view(value) == "1";
	}();
	if (enabled) {
		Detail::StartPeriodicWriter();
	}
	return enabled;
}

inline uint64_t NewSubmissionId() noexcept {
	return Detail::Get().next_submission.fetch_add(1, std::memory_order_relaxed);
}

inline uint64_t LastSubmissionId() noexcept {
	return Detail::Get().next_submission.load(std::memory_order_relaxed) - 1;
}

inline void Record(Entry entry) {
	if (!Enabled()) {
		return;
	}
	if (entry.ms == 0) {
		entry.ms = Detail::NowMs();
	}
	auto& state = Detail::Get();
	std::lock_guard lock(state.mutex);
	state.entries[state.head] = entry;
	state.head                = (state.head + 1u) % Capacity;
	if (state.count < Capacity) {
		++state.count;
	}
}

inline void Dump(std::string_view reason) {
	if (!Enabled()) {
		return;
	}
	Log::WriteToConsoleAndLog(Detail::FormatSnapshot(reason));
}

}

}

#endif
