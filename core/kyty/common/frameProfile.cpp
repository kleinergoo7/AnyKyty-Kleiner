#include "common/frameProfile.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <x86intrin.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

#include <fmt/format.h>

namespace Common::FrameProfile {

namespace Detail {
std::atomic<bool> g_on {false};
}

namespace {

constexpr size_t MaxThreads = 32;
constexpr size_t MaxNodes   = 128;
constexpr size_t RingSize   = 64;

constexpr std::array<std::string_view, StageCount> StageNames {
    "other",       "idle",       "callback", "urgent",      "dispatch",   "draw",
    "pipeline_lookup", "compile_wait", "prepare_bindings", "tables", "bind_images", "bind_buffers",
    "image_heap",  "commit",     "descriptor_writes", "reset_bindings", "barriers", "flush",
    "submit",      "replay",     "wait",     "mirror",      "parse"};

constexpr std::array<std::string_view, CounterCount> CounterNames {
    "dispatches", "draws", "descriptors_written", "table_slots_resolved",
    "pipelines_missed", "waits", "submits", "callbacks"};

constexpr std::array<std::string_view, KindCount> KindNames {"other",  "guest",  "execute", "resolve",
                                                             "record", "submit_ahead", "mirror", "compile"};

uint64_t Tsc() noexcept {
	return __rdtsc();
}

uint64_t SteadyNs() noexcept {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	        .count());
}

struct CpuClock {
#ifdef _WIN32
	HANDLE handle = nullptr;
#else
	clockid_t id    = 0;
	bool      valid = false;
#endif

	void Bind() noexcept {
#ifdef _WIN32
		handle = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId());
#else
		valid = pthread_getcpuclockid(pthread_self(), &id) == 0;
#endif
	}

	bool Read(uint64_t& ns) const noexcept {
#ifdef _WIN32
		FILETIME created {}, exited {}, kernel {}, user {};
		if (handle == nullptr || !GetThreadTimes(handle, &created, &exited, &kernel, &user)) return false;
		const auto value = [](const FILETIME& time) {
			return (static_cast<uint64_t>(time.dwHighDateTime) << 32u) | time.dwLowDateTime;
		};
		ns = (value(kernel) + value(user)) * 100u;
		return true;
#else
		timespec spec {};
		if (!valid || clock_gettime(id, &spec) != 0) return false;
		ns = static_cast<uint64_t>(spec.tv_sec) * 1'000'000'000u + static_cast<uint64_t>(spec.tv_nsec);
		return true;
#endif
	}
};

struct ThreadState {
	std::atomic<uint64_t> self[MaxNodes];
	std::atomic<uint64_t> counts[CounterCount];
	std::atomic<uint64_t> mark {0};
	std::atomic<uint64_t> cpu_ns {0};
	std::atomic<uint16_t> current {0};
	std::atomic<uint16_t> nodes {0};
	std::atomic<bool>     ready {false};
	uint8_t               stage[MaxNodes] {};
	uint16_t              parent[MaxNodes] {};
	uint16_t              child[MaxNodes][StageCount] {};
	ThreadKind            kind       = ThreadKind::Other;
	uint64_t              cpu_attach = 0;
	CpuClock              clock;
};

struct ThreadSnapshot {
	uint64_t self[MaxNodes];
	uint64_t counts[CounterCount];
	uint64_t cpu_ns;
	uint16_t nodes;
	bool     valid;
};

struct Snapshot {
	uint64_t       frame     = 0;
	uint64_t       tsc       = 0;
	uint64_t       steady_ns = 0;
	int32_t        gpu_slot  = -1;
	int32_t        flipper   = -1;
	uint32_t       threads   = 0;
	uint64_t       dropped   = 0;
	ThreadSnapshot thread[MaxThreads];
};

struct State {
	std::unique_ptr<ThreadState[]> threads;
	std::atomic<uint32_t>          thread_count {0};
	std::unique_ptr<Snapshot[]>    ring;
	std::atomic<uint64_t>          ring_write {0};
	std::atomic<uint64_t>          ring_read {0};
	std::atomic<uint64_t>          frame {0};
	std::atomic<uint64_t>          dropped {0};
	std::atomic<GpuTimer*>         gpu_timer {nullptr};
	std::atomic<bool>              stopping {false};
	std::FILE*                     file       = nullptr;
	uint32_t                       gpu_every  = 30;
	uint32_t                       partial_ms = 2000;
	uint64_t                       start_tsc  = 0;
	uint64_t                       start_ns   = 0;
	std::string                    path;
	std::thread                    writer;
};

State*               g_state = nullptr;
std::once_flag       g_configure_once;
std::mutex           g_start_mutex;
thread_local ThreadKind   t_kind  = ThreadKind::Other;
thread_local ThreadState* t_state = nullptr;
thread_local bool         t_full  = false;

void Bump(std::atomic<uint64_t>& value, uint64_t delta) noexcept {
	value.store(value.load(std::memory_order_relaxed) + delta, std::memory_order_relaxed);
}

void ReadCpu(ThreadState& state) noexcept {
	uint64_t ns = 0;
	if (state.clock.Read(ns)) state.cpu_ns.store(ns, std::memory_order_relaxed);
}

ThreadState* Attach() noexcept {
	auto* global = g_state;
	if (global == nullptr || t_full) return nullptr;
	const auto index = global->thread_count.fetch_add(1, std::memory_order_acq_rel);
	if (index >= MaxThreads) {
		t_full = true;
		return nullptr;
	}
	auto& state     = global->threads[index];
	state.kind      = t_kind;
	state.stage[0]  = static_cast<uint8_t>(Stage::Other);
	state.parent[0] = NoNode;
	state.clock.Bind();
	ReadCpu(state);
	state.cpu_attach = state.cpu_ns.load(std::memory_order_relaxed);
	state.mark.store(Tsc(), std::memory_order_relaxed);
	state.current.store(0, std::memory_order_relaxed);
	state.nodes.store(1, std::memory_order_release);
	state.ready.store(true, std::memory_order_release);
	t_state = &state;
	return &state;
}

ThreadState* Current() noexcept {
	return t_state != nullptr ? t_state : Attach();
}

void Capture(State& global, Snapshot& snapshot, uint64_t now) noexcept {
	const auto count = std::min<uint32_t>(global.thread_count.load(std::memory_order_acquire), MaxThreads);
	snapshot.threads = count;
	for (uint32_t index = 0; index < count; ++index) {
		auto& state = global.threads[index];
		auto& out   = snapshot.thread[index];
		out.valid   = state.ready.load(std::memory_order_acquire);
		if (!out.valid) continue;
		const auto nodes = state.nodes.load(std::memory_order_acquire);
		out.nodes        = nodes;
		for (uint16_t node = 0; node < nodes; ++node) out.self[node] = state.self[node].load(std::memory_order_relaxed);
		for (size_t counter = 0; counter < CounterCount; ++counter) {
			out.counts[counter] = state.counts[counter].load(std::memory_order_relaxed);
		}
		const auto current = state.current.load(std::memory_order_relaxed);
		const auto mark    = state.mark.load(std::memory_order_relaxed);
		if (current < nodes && now > mark) out.self[current] += now - mark;
		ReadCpu(state);
		out.cpu_ns = state.cpu_ns.load(std::memory_order_relaxed);
	}
}

std::string PathOf(const ThreadState& state, uint16_t node) {
	std::array<uint8_t, MaxNodes> stages {};
	size_t                        depth = 0;
	for (auto at = node; at != 0 && at != NoNode && depth < stages.size(); at = state.parent[at]) {
		stages[depth++] = state.stage[at];
	}
	std::string path(KindNames[static_cast<size_t>(state.kind)]);
	while (depth > 0) {
		path += ';';
		path += StageNames[stages[--depth]];
	}
	return path;
}

class Writer {
public:
	explicit Writer(State& state): m_state(state) {}

	void Run() {
		Calibrate();
		m_base = std::make_unique<Snapshot>();
		m_base->tsc       = m_state.start_tsc;
		m_base->steady_ns = m_state.start_ns;
		m_partial         = std::make_unique<Snapshot>();
		m_last_line_ns    = SteadyNs();
		for (;;) {
			const bool stopping = m_state.stopping.load(std::memory_order_acquire);
			bool       wrote    = Drain(stopping);
			const auto now_ns   = SteadyNs();
			if (!stopping && Empty() && now_ns - m_last_line_ns >= uint64_t {m_state.partial_ms} * 1'000'000u) {
				m_partial->frame     = m_state.frame.load(std::memory_order_relaxed) + 1;
				m_partial->gpu_slot  = -1;
				m_partial->flipper   = m_flipper;
				m_partial->dropped   = 0;
				const auto tsc       = Tsc();
				m_partial->steady_ns = SteadyNs();
				m_partial->tsc       = tsc;
				Capture(m_state, *m_partial, tsc);
				Write(*m_partial, true, std::nullopt);
				m_last_line_ns = now_ns;
				wrote          = true;
			}
			if (wrote) std::fflush(m_state.file);
			if (stopping) break;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}

private:
	void Calibrate() {
		const auto tsc0 = Tsc();
		const auto ns0  = SteadyNs();
		while (SteadyNs() - ns0 < 20'000'000u) std::this_thread::sleep_for(std::chrono::milliseconds(1));
		const auto tsc1 = Tsc();
		const auto ns1  = SteadyNs();
		m_ticks_per_ms  = static_cast<double>(tsc1 - tsc0) * 1e6 / static_cast<double>(ns1 - ns0);
	}

	void Refine(uint64_t tsc, uint64_t ns) {
		if (ns > m_state.start_ns + 1'000'000'000u && tsc > m_state.start_tsc) {
			m_ticks_per_ms = static_cast<double>(tsc - m_state.start_tsc) * 1e6 / static_cast<double>(ns - m_state.start_ns);
		}
	}

	[[nodiscard]] bool Empty() const {
		return m_state.ring_read.load(std::memory_order_relaxed) == m_state.ring_write.load(std::memory_order_acquire);
	}

	bool Drain(bool stopping) {
		bool wrote = false;
		for (;;) {
			const auto read = m_state.ring_read.load(std::memory_order_relaxed);
			if (read == m_state.ring_write.load(std::memory_order_acquire)) return wrote;
			auto&                 entry = m_state.ring[read % RingSize];
			std::optional<double> gpu;
			if (entry.gpu_slot >= 0) {
				auto* timer = m_state.gpu_timer.load(std::memory_order_acquire);
				double ms   = 0;
				const auto result = timer != nullptr ? timer->Read(entry.gpu_slot, ms) : GpuTimer::Result::Lost;
				if (result == GpuTimer::Result::Pending && !stopping && SteadyNs() - entry.steady_ns < 2'000'000'000u) {
					return wrote;
				}
				if (result == GpuTimer::Result::Ready) gpu = ms;
			}
			if (entry.flipper >= 0) m_flipper = entry.flipper;
			Write(entry, false, gpu);
			std::swap(*m_base, entry);
			m_state.ring_read.store(read + 1, std::memory_order_release);
			m_last_line_ns = SteadyNs();
			wrote          = true;
		}
	}

	[[nodiscard]] double Ms(uint64_t ticks) const {
		return static_cast<double>(ticks) / m_ticks_per_ms;
	}

	void Write(const Snapshot& now, bool partial, std::optional<double> gpu) {
		Refine(now.tsc, now.steady_ns);
		const auto& base = *m_base;
		const auto  execute = now.flipper >= 0 && static_cast<uint32_t>(now.flipper) < now.threads
		                          ? static_cast<size_t>(m_state.threads[now.flipper].kind)
		                          : static_cast<size_t>(ThreadKind::Execute);
		std::array<double, KindCount>                         cpu {};
		std::array<bool, KindCount>                           present {};
		std::array<std::array<uint64_t, StageCount>, KindCount> stages {};
		std::array<uint64_t, CounterCount>                    counts {};
		uint64_t                                              compile_wait = 0;
		std::map<std::string, uint64_t>                       paths;
		for (uint32_t index = 0; index < now.threads; ++index) {
			const auto& thread = now.thread[index];
			if (!thread.valid) continue;
			const auto& state  = m_state.threads[index];
			const bool  had    = index < base.threads && base.thread[index].valid;
			const auto  kind   = static_cast<size_t>(state.kind);
			present[kind]      = true;
			const auto cpu_was = had ? base.thread[index].cpu_ns : state.cpu_attach;
			cpu[kind] += thread.cpu_ns > cpu_was ? static_cast<double>(thread.cpu_ns - cpu_was) / 1e6 : 0.0;
			for (size_t counter = 0; counter < CounterCount; ++counter) {
				const auto was = had ? base.thread[index].counts[counter] : 0;
				counts[counter] += thread.counts[counter] > was ? thread.counts[counter] - was : 0;
			}
			for (uint16_t node = 0; node < thread.nodes; ++node) {
				const auto was   = had && node < base.thread[index].nodes ? base.thread[index].self[node] : 0;
				const auto delta = thread.self[node] > was ? thread.self[node] - was : 0;
				if (delta == 0) continue;
				const auto stage = state.stage[node];
				stages[kind][stage] += delta;
				if (stage == static_cast<uint8_t>(Stage::CompileWait)) compile_wait += delta;
				paths[PathOf(state, node)] += delta;
			}
		}
		const auto wall = now.tsc > base.tsc ? now.tsc - base.tsc : 0;
		std::string line;
		line.reserve(2048);
		line += fmt::format("{{\"frame\":{},\"t\":{:.3f},\"wall_ms\":{:.3f}", now.frame,
		                    static_cast<double>(now.steady_ns - m_state.start_ns) / 1e9, Ms(wall));
		if (partial) line += ",\"partial\":true";
		line += fmt::format(",\"stage_thread\":\"{}\"", KindNames[execute]);
		line += ",\"threads\":{";
		bool first = true;
		for (size_t kind = 0; kind < KindCount; ++kind) {
			if (!present[kind]) continue;
			line += fmt::format("{}\"{}\":{:.3f}", first ? "" : ",", KindNames[kind], cpu[kind]);
			first = false;
		}
		line += fmt::format("{}\"compile_wait\":{:.3f}}}", first ? "" : ",", Ms(compile_wait));
		line += ",\"stages\":{";
		first = true;
		for (size_t stage = 0; stage < StageCount; ++stage) {
			if (Ms(stages[execute][stage]) < 0.0005) continue;
			line += fmt::format("{}\"{}\":{:.3f}", first ? "" : ",", StageNames[stage], Ms(stages[execute][stage]));
			first = false;
		}
		line += "},\"side\":{";
		bool first_kind = true;
		for (size_t kind = 0; kind < KindCount; ++kind) {
			if (kind == execute || !present[kind]) continue;
			std::string inner;
			for (size_t stage = 0; stage < StageCount; ++stage) {
				if (Ms(stages[kind][stage]) < 0.0005) continue;
				inner += fmt::format("{}\"{}\":{:.3f}", inner.empty() ? "" : ",", StageNames[stage], Ms(stages[kind][stage]));
			}
			if (inner.empty()) continue;
			line += fmt::format("{}\"{}\":{{{}}}", first_kind ? "" : ",", KindNames[kind], inner);
			first_kind = false;
		}
		line += "},\"counts\":{";
		for (size_t counter = 0; counter < CounterCount; ++counter) {
			line += fmt::format("{}\"{}\":{}", counter == 0 ? "" : ",", CounterNames[counter], counts[counter]);
		}
		line += "},\"gpu_ms\":";
		line += gpu ? fmt::format("{:.3f}", *gpu) : std::string("null");
		if (now.dropped != 0) line += fmt::format(",\"dropped\":{}", now.dropped);
		line += ",\"paths\":{";
		first = true;
		for (const auto& [path, ticks]: paths) {
			const auto ms = Ms(ticks);
			if (ms < 0.0005) continue;
			line += fmt::format("{}\"{}\":{:.3f}", first ? "" : ",", path, ms);
			first = false;
		}
		line += "}}\n";
		std::fwrite(line.data(), 1, line.size(), m_state.file);
	}

	State&                    m_state;
	std::unique_ptr<Snapshot> m_base;
	std::unique_ptr<Snapshot> m_partial;
	double                    m_ticks_per_ms = 1e6;
	int32_t                   m_flipper      = -1;
	uint64_t                  m_last_line_ns = 0;
};

void WriteMeta(State& state) {
	std::string line = fmt::format("{{\"meta\":{{\"version\":1,\"gpu_every\":{},\"partial_ms\":{},\"stages\":[",
	                               state.gpu_every, state.partial_ms);
	for (size_t stage = 0; stage < StageCount; ++stage) line += fmt::format("{}\"{}\"", stage == 0 ? "" : ",", StageNames[stage]);
	line += "],\"counts\":[";
	for (size_t counter = 0; counter < CounterCount; ++counter) {
		line += fmt::format("{}\"{}\"", counter == 0 ? "" : ",", CounterNames[counter]);
	}
	line += "],\"threads\":[";
	for (size_t kind = 0; kind < KindCount; ++kind) line += fmt::format("{}\"{}\"", kind == 0 ? "" : ",", KindNames[kind]);
	line += "]}}\n";
	std::fwrite(line.data(), 1, line.size(), state.file);
	std::fflush(state.file);
}

}

std::string_view StageName(Stage stage) {
	return StageNames[static_cast<size_t>(stage)];
}

std::string_view CounterName(Counter counter) {
	return CounterNames[static_cast<size_t>(counter)];
}

std::string_view KindName(ThreadKind kind) {
	return KindNames[static_cast<size_t>(kind)];
}

ThreadKind KindOfThreadName(std::string_view name) {
	if (name == "Thread_Gpu") return ThreadKind::Guest;
	if (name == "Thread_GpuExecute") return ThreadKind::Execute;
	if (name == "Thread_GpuResolve") return ThreadKind::Resolve;
	if (name == "Thread_GpuRecord") return ThreadKind::Record;
	if (name == "Thread_GpuSubmitAhead") return ThreadKind::SubmitAhead;
	if (name == "Thread_GuestMirror") return ThreadKind::Mirror;
	if (name.starts_with("Thread_Pipeline") || name == "Thread_ShaderCompile") return ThreadKind::Compile;
	return ThreadKind::Other;
}

namespace Detail {

uint16_t Enter(Stage stage) noexcept {
	auto* state = Current();
	if (state == nullptr) return NoNode;
	const auto now     = Tsc();
	const auto current = state->current.load(std::memory_order_relaxed);
	Bump(state->self[current], now - state->mark.load(std::memory_order_relaxed));
	state->mark.store(now, std::memory_order_relaxed);
	const auto index = static_cast<size_t>(stage);
	uint16_t   node  = current;
	if (state->stage[current] != index) {
		node = state->child[current][index];
		if (node == 0) {
			const auto nodes = state->nodes.load(std::memory_order_relaxed);
			if (nodes < MaxNodes) {
				node                         = nodes;
				state->stage[node]           = static_cast<uint8_t>(index);
				state->parent[node]          = current;
				state->child[current][index] = node;
				state->nodes.store(nodes + 1, std::memory_order_release);
			} else {
				node = current;
			}
		}
	}
	state->current.store(node, std::memory_order_relaxed);
	return current;
}

void Leave(uint16_t previous) noexcept {
	auto* state = t_state;
	if (state == nullptr) return;
	const auto now     = Tsc();
	const auto current = state->current.load(std::memory_order_relaxed);
	Bump(state->self[current], now - state->mark.load(std::memory_order_relaxed));
	state->mark.store(now, std::memory_order_relaxed);
	state->current.store(previous, std::memory_order_relaxed);
}

void Add(Counter counter, uint64_t count) noexcept {
	auto* state = Current();
	if (state != nullptr) Bump(state->counts[static_cast<size_t>(counter)], count);
}

}

bool Start(const std::string& directory, uint32_t gpu_every, uint32_t partial_ms) {
	std::scoped_lock lock(g_start_mutex);
	if (g_state != nullptr) return false;
	std::error_code error;
	std::filesystem::create_directories(directory, error);
	const auto path = (std::filesystem::path(directory) / "frames.jsonl").string();
	auto*      file = std::fopen(path.c_str(), "wb");
	if (file == nullptr) {
		std::fprintf(stderr, "[kyty-frame-profile] off: cannot write %s\n", path.c_str());
		return false;
	}
	auto* state       = new State;
	state->threads    = std::make_unique<ThreadState[]>(MaxThreads);
	state->ring       = std::make_unique<Snapshot[]>(RingSize);
	state->file       = file;
	state->path       = path;
	state->gpu_every  = gpu_every;
	state->partial_ms = std::max<uint32_t>(partial_ms, 10);
	state->start_tsc  = Tsc();
	state->start_ns   = SteadyNs();
	WriteMeta(*state);
	g_state = state;
	state->writer = std::thread([state] { Writer(*state).Run(); });
	Detail::g_on.store(true, std::memory_order_release);
	std::fprintf(stderr, "[kyty-frame-profile] on: one line per flip in %s, GPU time on %s, partial lines every %u ms\n",
	             path.c_str(), gpu_every != 0 ? fmt::format("one frame in {}", gpu_every).c_str() : "no frame",
	             state->partial_ms);
	return true;
}

void Configure() {
	std::call_once(g_configure_once, [] {
		const char* directory = std::getenv("KYTY_FRAME_PROFILE");
		if (directory == nullptr || *directory == '\0') return;
		uint32_t    every = 30;
		const char* text  = std::getenv("KYTY_FRAME_PROFILE_GPU_EVERY");
		if (text != nullptr && *text != '\0') every = static_cast<uint32_t>(std::strtoul(text, nullptr, 10));
		Start(directory, every, 2000);
	});
}

void NameThread(const char* name) noexcept {
	if (name == nullptr) return;
	t_kind = KindOfThreadName(name);
	Configure();
	if (On() && t_state == nullptr) Attach();
}

void Stop() {
	std::scoped_lock lock(g_start_mutex);
	auto* state = g_state;
	if (state == nullptr || state->stopping.load(std::memory_order_relaxed)) return;
	state->stopping.store(true, std::memory_order_release);
	if (state->writer.joinable()) state->writer.join();
	Detail::g_on.store(false, std::memory_order_release);
	state->gpu_timer.store(nullptr, std::memory_order_release);
	std::fclose(state->file);
	state->file = nullptr;
}

uint32_t GpuEvery() noexcept {
	auto* state = g_state;
	return state != nullptr && On() ? state->gpu_every : 0;
}

uint64_t OpenFrame() noexcept {
	auto* state = g_state;
	return state != nullptr ? state->frame.load(std::memory_order_relaxed) + 1 : 0;
}

void SetGpuTimer(GpuTimer* timer) noexcept {
	auto* state = g_state;
	if (state != nullptr) state->gpu_timer.store(timer, std::memory_order_release);
}

void EndFrame(int32_t gpu_slot) noexcept {
	auto* global = g_state;
	if (global == nullptr || !On()) return;
	auto* state = Current();
	const auto now = Tsc();
	if (state != nullptr) {
		const auto current = state->current.load(std::memory_order_relaxed);
		Bump(state->self[current], now - state->mark.load(std::memory_order_relaxed));
		state->mark.store(now, std::memory_order_relaxed);
	}
	const auto frame = global->frame.fetch_add(1, std::memory_order_relaxed) + 1;
	const auto write = global->ring_write.load(std::memory_order_relaxed);
	if (write - global->ring_read.load(std::memory_order_acquire) >= RingSize) {
		global->dropped.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	auto& snapshot     = global->ring[write % RingSize];
	snapshot.frame     = frame;
	snapshot.tsc       = now;
	snapshot.steady_ns = SteadyNs();
	snapshot.gpu_slot  = gpu_slot;
	snapshot.flipper   = state != nullptr ? static_cast<int32_t>(state - global->threads.get()) : -1;
	snapshot.dropped   = global->dropped.exchange(0, std::memory_order_relaxed);
	Capture(*global, snapshot, now);
	global->ring_write.store(write + 1, std::memory_order_release);
}

}
