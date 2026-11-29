#include "graphics/host_gpu/trackerTrace.h"

#include "common/timer.h"

#if defined(ANYPS5_KYTY_TRACKER_REPLAY)
#include "TrackerReplay.hpp"
#endif

#include <atomic>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <limits>
#include <string>
#include <thread>

#if defined(ANYPS5_KYTY_TRACKER_TRACE)
#if defined(__linux__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <windows.h>
#include <winioctl.h>
#endif
#if defined(__x86_64__)
#include <xmmintrin.h>
#endif
#endif

namespace Libs::Graphics::TrackerTrace {

#if defined(ANYPS5_KYTY_TRACKER_TRACE)

namespace {

constexpr uint64_t HeaderWords      = 8;
constexpr size_t   ThreadEventWords = size_t {1} << 20;
constexpr uint32_t FlagFault        = 1u;
constexpr uint32_t FlagOverflow     = 2u;
#if defined(__linux__)
constexpr uint64_t Chunk = 64ull << 20;
#endif

struct Writer {
#if defined(__linux__)
	int                    fd    = -1;
#else
	HANDLE                 file = INVALID_HANDLE_VALUE;
	HANDLE                 mapping = nullptr;
#endif
	uint8_t*               base  = nullptr;
	uint64_t               limit = 0;
	std::atomic<uint64_t>  reserved {0};
	std::atomic<uint64_t>  mapped {0};
	std::atomic<uint32_t>  mapping_lock {0};
	std::atomic<bool>      full {false};
	std::atomic<bool>      closing {false};
	std::atomic<bool>      finalized {false};
	std::atomic<uint64_t>  active {0};
	std::atomic<uint64_t>  live_operations {0};
	std::atomic<uint64_t>  seq {0};
	std::atomic<RoleQuery> roles {nullptr};
};

Writer g_writer;

struct ThreadState {
	uint32_t tid;
	bool     announced;
	bool     overflow;
	uint32_t fault_depth;
	Call*    current;
	uint64_t* events;
	size_t   used;
	~ThreadState() {
		if (events == nullptr) return;
#if defined(__linux__)
		::munmap(events, ThreadEventWords * 8);
#else
		::VirtualFree(events, 0, MEM_RELEASE);
#endif
	}
};

thread_local ThreadState t_state;
#if defined(__linux__)
static_assert(std::atomic<bool>::is_always_lock_free);
thread_local std::atomic<bool> t_mapping {false};
#endif

#if defined(__linux__)
void Relax() noexcept {
#if defined(__x86_64__)
	_mm_pause();
#endif
}
#endif

#if defined(_WIN32)
std::wstring ExpandPath(const wchar_t* value) {
	std::wstring out;
	for (const wchar_t* at = value; *at != L'\0';) {
		if (at[0] == L'$' && at[1] == L'{') {
			const wchar_t* close = std::wcschr(at + 2, L'}');
			if (close != nullptr) {
				const std::wstring name(at + 2, close);
				if (const wchar_t* expanded = _wgetenv(name.c_str()); expanded != nullptr) {
					out += expanded;
				}
				at = close + 1;
				continue;
			}
		}
		out += *at++;
	}
	return out;
}

std::string PathForLog(const std::wstring& path) {
	const int bytes = ::WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
	if (bytes <= 0) return "<configured path>";
	std::string result(static_cast<size_t>(bytes), '\0');
	if (::WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, result.data(), bytes, nullptr, nullptr) <= 0)
		return "<configured path>";
	result.pop_back();
	return result;
}
#else
std::string ExpandPath(const char* value) {
	std::string out;
	for (const char* at = value; *at != '\0';) {
		if (at[0] == '$' && at[1] == '{') {
			const char* close = std::strchr(at + 2, '}');
			if (close != nullptr) {
				const std::string name(at + 2, close);
				if (const char* expanded = std::getenv(name.c_str()); expanded != nullptr) {
					out += expanded;
				}
				at = close + 1;
				continue;
			}
		}
		out += *at++;
	}
	return out;
}
#endif

bool MapUpTo(uint64_t end) noexcept {
#if defined(__linux__)
	for (;;) {
		auto have = g_writer.mapped.load(std::memory_order_acquire);
		if (have >= end) {
			return true;
		}
		uint32_t expected = 0;
		t_mapping.store(true, std::memory_order_relaxed);
		if (g_writer.mapping_lock.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
			have = g_writer.mapped.load(std::memory_order_acquire);
			while (have < end) {
				const auto bytes = std::min(Chunk, g_writer.limit - have);
				const auto grown = have + bytes;
				if (::ftruncate(g_writer.fd, static_cast<off_t>(grown)) != 0 ||
				    ::mmap(g_writer.base + have, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, g_writer.fd,
				           static_cast<off_t>(have)) == MAP_FAILED) {
					g_writer.full.store(true, std::memory_order_release);
					g_writer.mapping_lock.store(0, std::memory_order_release);
					t_mapping.store(false, std::memory_order_relaxed);
					return false;
				}
				have = grown;
				g_writer.mapped.store(have, std::memory_order_release);
			}
			g_writer.mapping_lock.store(0, std::memory_order_release);
			t_mapping.store(false, std::memory_order_relaxed);
			return true;
		}
		t_mapping.store(false, std::memory_order_relaxed);
		if (g_writer.full.load(std::memory_order_acquire)) {
			return false;
		}
		Relax();
	}
#else
	return g_writer.base != nullptr && end <= g_writer.limit;
#endif
}

uint64_t* Reserve(size_t words) noexcept {
#if defined(__linux__)
	if (t_mapping.load(std::memory_order_relaxed)) {
		return nullptr;
	}
#endif
	if (g_writer.finalized.load(std::memory_order_seq_cst) || g_writer.full.load(std::memory_order_relaxed)) {
		return nullptr;
	}
	g_writer.active.fetch_add(1, std::memory_order_seq_cst);
	if (g_writer.finalized.load(std::memory_order_seq_cst) || g_writer.full.load(std::memory_order_acquire)) {
		g_writer.active.fetch_sub(1, std::memory_order_seq_cst);
		return nullptr;
	}
	const auto bytes  = static_cast<uint64_t>(words) * 8;
	const auto offset = g_writer.reserved.fetch_add(bytes, std::memory_order_relaxed);
	if (offset > g_writer.limit || bytes > g_writer.limit - offset) {
		g_writer.full.store(true, std::memory_order_release);
		g_writer.active.fetch_sub(1, std::memory_order_seq_cst);
		return nullptr;
	}
	if (!MapUpTo(offset + bytes)) {
		g_writer.active.fetch_sub(1, std::memory_order_seq_cst);
		return nullptr;
	}
	if (g_writer.finalized.load(std::memory_order_seq_cst)) {
		g_writer.full.store(true, std::memory_order_seq_cst);
		g_writer.active.fetch_sub(1, std::memory_order_seq_cst);
		return nullptr;
	}
	return reinterpret_cast<uint64_t*>(g_writer.base + offset);
}

void Publish(uint64_t* record, Op op, size_t args, size_t results, size_t total) noexcept {
	uint64_t hash = 0x6A09E667F3BCC908ull;
	for (size_t index = 1; index < total; index++) {
		hash = (hash ^ record[index]) * 0x100000001B3ull;
	}
	const uint64_t check  = (hash ^ (hash >> 32) ^ (hash >> 16)) & 0xFFFFu;
	const uint64_t header = RecordMagic | (static_cast<uint64_t>(op) << 8) | (static_cast<uint64_t>(args) << 16) |
	                        (static_cast<uint64_t>(results) << 20) | (static_cast<uint64_t>(total) << 24) |
	                        (check << 48);
	__atomic_store_n(record, header, __ATOMIC_RELEASE);
	g_writer.active.fetch_sub(1, std::memory_order_seq_cst);
}

void Announce() noexcept {
	auto& state     = t_state;
	state.announced = true;
#if defined(__linux__)
	state.tid       = static_cast<uint32_t>(::syscall(SYS_gettid));
	char name[17]   = {};
	(void)::prctl(PR_GET_NAME, name, 0, 0, 0);
#else
	state.tid       = ::GetCurrentThreadId();
	char name[17]   = {};
#endif
	uint64_t words[2] = {};
	std::memcpy(words, name, 16);
	const auto     query = g_writer.roles.load(std::memory_order_acquire);
	const uint64_t roles = query != nullptr ? query() : 0;
	constexpr size_t total = RecordFixedWords + 4;
	auto* record = Reserve(total);
	if (record == nullptr) {
		return;
	}
	record[1] = state.tid;
	record[2] = 0;
	record[3] = 0;
	record[4] = Common::SteadyNs();
	record[5] = 0;
	record[6] = state.tid;
	record[7] = roles;
	record[8] = words[0];
	record[9] = words[1];
	Publish(record, Op::Thread, 4, 0, total);
}

uint64_t* Events() noexcept {
	auto& state = t_state;
	if (state.events == nullptr) {
#if defined(__linux__)
		void* memory = ::mmap(nullptr, ThreadEventWords * 8, PROT_READ | PROT_WRITE,
		                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (memory == MAP_FAILED) {
			return nullptr;
		}
#else
		void* memory = ::VirtualAlloc(nullptr, ThreadEventWords * 8, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (memory == nullptr) return nullptr;
#endif
		state.events = static_cast<uint64_t*>(memory);
	}
	return state.events;
}

void WriteStandalone(Ev kind, const uint64_t* words, size_t count) noexcept {
	const size_t total  = RecordFixedWords + 1 + count;
	auto*        record = Reserve(total);
	if (record == nullptr) {
		return;
	}
	record[1] = t_state.tid | (static_cast<uint64_t>(t_state.fault_depth != 0 ? FlagFault : 0) << 32);
	record[2] = 0;
	record[3] = t_state.current != nullptr ? 1 : 0;
	record[4] = Common::SteadyNs();
	record[5] = 0;
	record[6] = static_cast<uint64_t>(kind) | (static_cast<uint64_t>(count) << 8);
	for (size_t index = 0; index < count; index++) {
		record[7 + index] = words[index];
	}
	Publish(record, Op::Standalone, 0, 0, total);
}

void FinalizeWriter() noexcept {
	if (g_writer.base == nullptr || g_writer.closing.exchange(true, std::memory_order_seq_cst)) return;
	const auto deadline = Common::SteadyNs() + 250'000'000ull;
	while (g_writer.live_operations.load(std::memory_order_seq_cst) != 0 && Common::SteadyNs() < deadline) {
		std::this_thread::yield();
	}
	const bool operations_left = g_writer.live_operations.load(std::memory_order_seq_cst) != 0;
	g_writer.finalized.store(true, std::memory_order_seq_cst);
	g_enabled = false;
	while (!operations_left && g_writer.active.load(std::memory_order_seq_cst) != 0 && Common::SteadyNs() < deadline) {
		std::this_thread::yield();
	}
	const bool lost = g_writer.full.load(std::memory_order_seq_cst);
	g_writer.full.store(true, std::memory_order_seq_cst);
	if (operations_left || g_writer.active.load(std::memory_order_seq_cst) != 0 || lost) {
		std::fputs("[kyty-tracker-trace] incomplete capture at shutdown: trace stays unfinalized\n", stderr);
		return;
	}
	const auto used = std::min(g_writer.reserved.load(std::memory_order_acquire),
	                           g_writer.mapped.load(std::memory_order_acquire));
	auto* header_used = reinterpret_cast<uint64_t*>(g_writer.base) + 6;
	__atomic_store_n(header_used, used, __ATOMIC_RELEASE);
#if defined(__linux__)
	if (::msync(g_writer.base, used, MS_SYNC) != 0 || ::ftruncate(g_writer.fd, static_cast<off_t>(used)) != 0) {
		__atomic_store_n(header_used, 0, __ATOMIC_RELEASE);
		(void)::msync(g_writer.base, HeaderWords * sizeof(uint64_t), MS_SYNC);
		std::fputs("[kyty-tracker-trace] capture flush or truncate failed: trace stays unfinalized\n", stderr);
		(void)::close(g_writer.fd);
		return;
	}
	::close(g_writer.fd);
#else
	if (!::FlushViewOfFile(g_writer.base, used)) {
		__atomic_store_n(header_used, 0, __ATOMIC_RELEASE);
		(void)::FlushViewOfFile(g_writer.base, HeaderWords * sizeof(uint64_t));
		std::fputs("[kyty-tracker-trace] capture flush failed: trace stays unfinalized\n", stderr);
		(void)::UnmapViewOfFile(g_writer.base);
		(void)::CloseHandle(g_writer.mapping);
		(void)::CloseHandle(g_writer.file);
		return;
	}
	::UnmapViewOfFile(g_writer.base);
	::CloseHandle(g_writer.mapping);
	LARGE_INTEGER offset;
	offset.QuadPart = static_cast<LONGLONG>(used);
	if (!::SetFilePointerEx(g_writer.file, offset, nullptr, FILE_BEGIN) || !::SetEndOfFile(g_writer.file)) {
		std::fputs("[kyty-tracker-trace] capture truncate failed\n", stderr);
	}
	::CloseHandle(g_writer.file);
#endif
}

bool Init() {
	#if defined(_WIN32)
	const wchar_t* value = _wgetenv(L"KYTY_TRACKER_TRACE");
	if (value == nullptr || value[0] == L'\0') return false;
	const auto path = ExpandPath(value);
	const auto path_for_log = PathForLog(path);
	#else
	const char* value = std::getenv("KYTY_TRACKER_TRACE");
	if (value == nullptr || value[0] == '\0') {
		return false;
	}
	const auto path = ExpandPath(value);
	const auto& path_for_log = path;
	#endif
	uint64_t   limit_mb = 8192;
	if (const char* mb = std::getenv("KYTY_TRACKER_TRACE_LIMIT_MB"); mb != nullptr && mb[0] != '\0') {
		const auto [end, error] = std::from_chars(mb, mb + std::strlen(mb), limit_mb);
		if (error != std::errc {} || *end != '\0' || limit_mb == 0 ||
		    limit_mb > (std::numeric_limits<int64_t>::max() >> 20) ||
		    limit_mb > (std::numeric_limits<size_t>::max() >> 20)) {
			std::fprintf(stderr, "[kyty-tracker-trace] invalid KYTY_TRACKER_TRACE_LIMIT_MB: tracing stays off\n");
			return false;
		}
	}
	const uint64_t limit = limit_mb << 20;
	#if defined(__linux__)
	const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		std::fprintf(stderr, "[kyty-tracker-trace] cannot open %s: tracing stays off\n", path_for_log.c_str());
		return false;
	}
	void* base = ::mmap(nullptr, limit, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (base == MAP_FAILED) {
		::close(fd);
		std::fprintf(stderr, "[kyty-tracker-trace] cannot reserve %llu MiB: tracing stays off\n",
		             static_cast<unsigned long long>(limit >> 20));
		return false;
	}
	g_writer.fd    = fd;
	g_writer.base  = static_cast<uint8_t*>(base);
	#else
	const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
	                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		std::fprintf(stderr, "[kyty-tracker-trace] cannot open %s: tracing stays off\n", path_for_log.c_str());
		return false;
	}
	DWORD returned = 0;
	if (!::DeviceIoControl(file, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr)) {
		::CloseHandle(file);
		std::fprintf(stderr, "[kyty-tracker-trace] cannot make %s sparse: tracing stays off\n", path_for_log.c_str());
		return false;
	}
	const HANDLE mapping = ::CreateFileMappingW(file, nullptr, PAGE_READWRITE, static_cast<DWORD>(limit >> 32),
	                                            static_cast<DWORD>(limit), nullptr);
	if (mapping == nullptr) {
		::CloseHandle(file);
		std::fprintf(stderr, "[kyty-tracker-trace] cannot map %s: tracing stays off\n", path_for_log.c_str());
		return false;
	}
	void* base = ::MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(limit));
	if (base == nullptr) {
		::CloseHandle(mapping);
		::CloseHandle(file);
		std::fprintf(stderr, "[kyty-tracker-trace] cannot reserve %llu MiB: tracing stays off\n",
		             static_cast<unsigned long long>(limit >> 20));
		return false;
	}
	g_writer.file = file;
	g_writer.mapping = mapping;
	g_writer.base = static_cast<uint8_t*>(base);
	g_writer.mapped.store(limit, std::memory_order_release);
	#endif
	g_writer.limit = limit;
	auto* header   = Reserve(HeaderWords);
	if (header == nullptr) {
		return false;
	}
	header[0] = FileMagic;
	header[1] = FileVersion;
	header[2] = 4096;
	header[3] = 4ull << 20;
	#if defined(__linux__)
	header[4] = static_cast<uint64_t>(::getpid());
	#else
	header[4] = ::GetCurrentProcessId();
	#endif
	header[5] = Common::SteadyNs();
	header[6] = 0;
	header[7] = limit;
	g_writer.active.fetch_sub(1, std::memory_order_seq_cst);
	std::atexit(Finalize);
	std::fprintf(stderr, "[kyty-tracker-trace] recording every memory tracker call into %s (at most %llu MiB)\n",
	             path_for_log.c_str(), static_cast<unsigned long long>(limit >> 20));
	return true;
}

const bool g_initialized = [] {
	const bool initialized = Init();
	g_enabled.store(initialized, std::memory_order_release);
	return initialized;
}();

}

void MarkIncomplete() noexcept {
	g_writer.full.store(true, std::memory_order_release);
}

void Finalize() noexcept {
	FinalizeWriter();
}

void SetRoleQuery(RoleQuery query) noexcept {
	g_writer.roles.store(query, std::memory_order_release);
}

uint64_t CurrentSeq() noexcept {
	#if defined(ANYPS5_KYTY_TRACKER_REPLAY)
	if (Replay::Active()) return Replay::CurrentSeq();
	#endif
	return g_writer.seq.load(std::memory_order_acquire);
}

void Event(Ev kind, const uint64_t* words, size_t count) noexcept {
	if (!Enabled()) return;
	#if defined(ANYPS5_KYTY_TRACKER_REPLAY)
	if (Replay::Active()) {
		Replay::OnEvent(static_cast<uint8_t>(kind), words, count);
		return;
	}
	#endif
	auto& state = t_state;
	if (state.current == nullptr) {
		if (g_writer.closing.load(std::memory_order_seq_cst)) {
			g_writer.full.store(true, std::memory_order_seq_cst);
			return;
		}
		g_writer.live_operations.fetch_add(1, std::memory_order_seq_cst);
		if (g_writer.closing.load(std::memory_order_seq_cst)) {
			g_writer.full.store(true, std::memory_order_seq_cst);
			g_writer.live_operations.fetch_sub(1, std::memory_order_seq_cst);
			return;
		}
		if (!state.announced) {
			Announce();
		}
		WriteStandalone(kind, words, count);
		g_writer.live_operations.fetch_sub(1, std::memory_order_seq_cst);
		return;
	}
	auto* events = Events();
	if (events == nullptr || state.used + 1 + count > ThreadEventWords) {
		state.overflow = true;
		return;
	}
	events[state.used] = static_cast<uint64_t>(kind) | (static_cast<uint64_t>(count) << 8);
	for (size_t index = 0; index < count; index++) {
		events[state.used + 1 + index] = words[index];
	}
	state.used += 1 + count;
}

void Call::Begin(Op op, const uint64_t* args, size_t count) noexcept {
	#if defined(ANYPS5_KYTY_TRACKER_REPLAY)
	if (Replay::Active()) {
		m_op = static_cast<uint8_t>(op);
		m_result_count = 0;
		for (auto& ordinal: m_ordinals) ordinal = 0;
		m_seq = Replay::OnBegin(m_op, args, count);
		m_active = true;
		return;
	}
	#endif
	if (g_writer.closing.load(std::memory_order_seq_cst)) {
		g_writer.full.store(true, std::memory_order_seq_cst);
		return;
	}
	if (g_writer.full.load(std::memory_order_relaxed)) {
		return;
	}
	g_writer.live_operations.fetch_add(1, std::memory_order_seq_cst);
	if (g_writer.closing.load(std::memory_order_seq_cst)) {
		g_writer.full.store(true, std::memory_order_seq_cst);
		g_writer.live_operations.fetch_sub(1, std::memory_order_seq_cst);
		return;
	}
	if (g_writer.full.load(std::memory_order_acquire)) {
		g_writer.live_operations.fetch_sub(1, std::memory_order_seq_cst);
		return;
	}
	auto& state = t_state;
	if (!state.announced) {
		Announce();
	}
	m_op           = static_cast<uint8_t>(op);
	m_arg_count    = static_cast<uint8_t>(count);
	m_result_count = 0;
	m_flags        = state.fault_depth != 0 ? FlagFault : 0;
	for (auto& ordinal: m_ordinals) {
		ordinal = 0;
	}
	for (size_t index = 0; index < count; index++) {
		m_args[index] = args[index];
	}
	m_seq         = g_writer.seq.fetch_add(1, std::memory_order_acq_rel) + 1;
	m_parent      = state.current != nullptr ? state.current->m_seq : 0;
	m_previous    = state.current;
	m_event_start = state.used;
	m_started     = Common::SteadyNs();
	state.current = this;
	m_active      = true;
}

void Call::End() noexcept {
	#if defined(ANYPS5_KYTY_TRACKER_REPLAY)
	if (Replay::Active()) {
		Replay::OnEnd(m_seq, m_results, m_result_count);
		m_active = false;
		return;
	}
	#endif
	auto&      state    = t_state;
	const auto duration = Common::SteadyNs() - m_started;
	const auto events   = state.used - m_event_start;
	const auto total    = RecordFixedWords + m_arg_count + m_result_count + events;
	if (state.overflow) {
		m_flags |= FlagOverflow;
	}
	if (auto* record = Reserve(total); record != nullptr) {
		record[1] = state.tid | (static_cast<uint64_t>(m_flags) << 32);
		record[2] = m_seq;
		record[3] = m_parent;
		record[4] = m_started;
		record[5] = duration;
		auto* out = record + RecordFixedWords;
		for (size_t index = 0; index < m_arg_count; index++) {
			*out++ = m_args[index];
		}
		for (size_t index = 0; index < m_result_count; index++) {
			*out++ = m_results[index];
		}
		if (events != 0) {
			std::memcpy(out, state.events + m_event_start, events * 8);
		}
		Publish(record, static_cast<Op>(m_op), m_arg_count, m_result_count, total);
	}
	state.used    = m_event_start;
	state.current = m_previous;
	if (state.current == nullptr) {
		state.overflow = false;
	}
	m_active = false;
	g_writer.live_operations.fetch_sub(1, std::memory_order_seq_cst);
}

void Call::CloseWindow(Callback kind, uint64_t begin) noexcept {
	const auto ordinal = m_ordinals[static_cast<size_t>(kind)]++;
	const auto end     = CurrentSeq();
	if (end != begin) {
		const uint64_t words[] = {static_cast<uint64_t>(kind) | (static_cast<uint64_t>(ordinal) << 8), begin, end};
		Event(Ev::Window, words, 3);
	}
}

void FaultScope::Enter() noexcept {
	t_state.fault_depth++;
}

void FaultScope::Leave() noexcept {
	t_state.fault_depth--;
}

#else

namespace {

const bool g_initialized = [] {
	if (const char* value = std::getenv("KYTY_TRACKER_TRACE"); value != nullptr && value[0] != '\0') {
		std::fprintf(stderr, "[kyty-tracker-trace] KYTY_TRACKER_TRACE requires an instrumented build\n");
	}
	return false;
}();

}

#endif

}
