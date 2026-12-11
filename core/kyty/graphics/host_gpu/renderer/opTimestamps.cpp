#include "graphics/host_gpu/renderer/opTimestamps.h"

#include "common/logging/log.h"
#include "graphics/host_gpu/graphicContext.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

namespace Libs::Graphics::OpTimestamps {
namespace {

constexpr uint32_t kMaxPairs   = 1u << 20u;
constexpr uint32_t kMaxQueries = kMaxPairs * 2u;
constexpr uint32_t kSlots      = 8192u;

struct Slot {
	uint64_t    seq    = UINT64_MAX;
	const char* kind   = "";
	uint64_t    shader = 0;
	uint64_t    tick   = 0;
	uint32_t    xyz[3] {};
};

struct State {
	std::mutex                 mutex;
	vk::Device                 device = nullptr;
	vk::QueryPool              pool   = nullptr;
	bool                       failed = false;
	std::atomic<uint32_t>      next {0};
	std::array<Slot, kSlots>   slots {};
	// Wedge-candidate tracking for Sample().
	uint32_t                   pending_pair = kInvalid;
	int64_t                    pending_since_ms = 0;
	uint64_t                   pending_logged_pair = UINT64_MAX;
};

State& GetState() {
	static State state;
	return state;
}

int64_t NowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(
	           std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

bool EnsureInit(const GraphicContext& graphics) {
	auto& state = GetState();
	if (state.pool != nullptr) return true;
	std::scoped_lock lock(state.mutex);
	if (state.pool != nullptr) return true;
	if (state.failed) return false;
	vk::QueryPoolCreateInfo info {.queryType = vk::QueryType::eTimestamp, .queryCount = kMaxQueries};
	vk::QueryPool           pool = nullptr;
	if (graphics.device.createQueryPool(&info, nullptr, &pool) != vk::Result::eSuccess) {
		Log::WriteToConsoleAndLog("[kyty-op-ts] query pool creation failed; op timestamps disabled\n");
		state.failed = true;
		return false;
	}
	graphics.device.resetQueryPool(pool, 0, kMaxQueries);
	state.device = graphics.device;
	state.pool   = pool;
	return true;
}

// Availability scan for pairs [first, first+pairs). Returns false on a hard
// error (e.g. device lost); unavailable entries read as 0.
bool ScanAvailable(State& state, uint32_t first_pair, uint32_t pairs, std::vector<uint64_t>& out) {
	out.assign(size_t {pairs} * 4u, 0);
	if (pairs == 0) return true;
	const uint32_t first_query = first_pair * 2u;
	const uint32_t queries     = pairs * 2u;
	const auto     result      = state.device.getQueryPoolResults(
            state.pool, first_query, queries, sizeof(uint64_t) * 2u * queries, out.data(),
            sizeof(uint64_t) * 2u, vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
	return result == vk::Result::eSuccess || result == vk::Result::eNotReady;
}

std::string Describe(const Slot& slot) {
	return std::string(slot.kind) + " shader=0x" + [&] {
		char buf[32];
		std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(slot.shader));
		return std::string(buf);
	}() + " tick=" + std::to_string(slot.tick) + " xyz=" + std::to_string(slot.xyz[0]) + "x" +
	       std::to_string(slot.xyz[1]) + "x" + std::to_string(slot.xyz[2]);
}

}  // namespace

bool Enabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_GPU_OP_TIMESTAMPS");
		return value != nullptr && value[0] != '\0' && value[0] != '0';
	}();
	return enabled;
}

uint32_t Alloc(const GraphicContext& graphics, const char* kind, uint64_t shader_hash, uint64_t tick,
               uint32_t x, uint32_t y, uint32_t z) {
	if (!Enabled()) return kInvalid;
	auto& state = GetState();
	if (!EnsureInit(graphics)) return kInvalid;
	const uint32_t pair = state.next.fetch_add(1, std::memory_order_relaxed);
	if (pair >= kMaxPairs) {
		static std::atomic_bool exhausted_logged {false};
		if (!exhausted_logged.exchange(true)) {
			Log::WriteToConsoleAndLog("[kyty-op-ts] pair budget exhausted; further ops untimestamped\n");
		}
		return kInvalid;
	}
	{
		std::scoped_lock lock(state.mutex);
		auto&            slot   = state.slots[pair % kSlots];
		slot.seq                = pair;
		slot.kind               = kind;
		slot.shader             = shader_hash;
		slot.tick               = tick;
		slot.xyz[0]             = x;
		slot.xyz[1]             = y;
		slot.xyz[2]             = z;
	}
	return pair;
}

namespace {
struct StampEntry {
	vk::QueryPool pool  = nullptr;
	uint32_t      index = 0;
	void          operator()(vk::CommandBuffer buffer) const {
		buffer.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, pool, index);
	}
};
}  // namespace

void Stamp(const CommandRecorder& buffer, uint32_t pair, bool end) {
	if (pair == kInvalid) return;
	auto& state = GetState();
	vk::QueryPool pool = nullptr;
	{
		std::scoped_lock lock(state.mutex);
		pool = state.pool;
	}
	if (pool == nullptr) return;
	buffer.RecordRaw(StampEntry {.pool = pool, .index = pair * 2u + (end ? 1u : 0u)});
}

void Sample() {
	if (!Enabled()) return;
	auto& state = GetState();
	if (state.pool == nullptr) return;
	const uint32_t last = state.next.load(std::memory_order_relaxed);
	if (last == 0) return;
	// Wide window: the recording thread runs ahead of the GPU, so the
	// wedged pair can be far behind the most recently allocated pairs.
	const uint32_t pairs = std::min<uint32_t>(last, kSlots);
	const uint32_t first = last - pairs;
	std::vector<uint64_t> out;
	bool                  ok = false;
	{
		std::scoped_lock lock(state.mutex);
		ok = ScanAvailable(state, first, pairs, out);
	}
	if (!ok) return;
	uint32_t pending = kInvalid;
	for (uint32_t i = 0; i < pairs; ++i) {
		const bool start_ready = out[size_t {i} * 4u + 1u] != 0;
		const bool end_ready   = out[size_t {i} * 4u + 3u] != 0;
		if (start_ready && !end_ready) {
			pending = first + i;
			break;
		}
	}
	const int64_t now = NowMs();
	std::scoped_lock lock(state.mutex);
	if (pending == kInvalid) {
		state.pending_pair       = kInvalid;
		state.pending_logged_pair = UINT64_MAX;
		return;
	}
	if (state.pending_pair != pending) {
		state.pending_pair       = pending;
		state.pending_since_ms   = now;
		state.pending_logged_pair = UINT64_MAX;
		return;
	}
	if (now - state.pending_since_ms >= 1500 && state.pending_logged_pair != pending) {
		state.pending_logged_pair = pending;
		const auto& slot          = state.slots[pending % kSlots];
		const std::string what    = slot.seq == pending ? Describe(slot) : "<slot overwritten>";
		std::fprintf(stderr,
		             "[kyty-op-ts] wedge candidate: pair %u (%s) start resolved, end pending for %lld ms\n",
		             pending, what.c_str(), static_cast<long long>(now - state.pending_since_ms));
		std::fflush(stderr);
	}
}

void Dump(std::FILE* out) {
	if (!Enabled() || out == nullptr) return;
	auto& state = GetState();
	if (state.pool == nullptr) {
		std::fputs("op-ts: not initialized\n", out);
		return;
	}
	const uint32_t last  = state.next.load(std::memory_order_relaxed);
	const uint32_t pairs = std::min<uint32_t>(last, kSlots);
	const uint32_t first = last - pairs;
	std::vector<uint64_t> results;
	bool                    ok = false;
	{
		std::scoped_lock lock(state.mutex);
		ok = ScanAvailable(state, first, pairs, results);
	}
	std::fprintf(out, "op-ts: allocated=%u scan_first=%u scan_ok=%d\n", last, first, ok ? 1 : 0);
	// Snapshot the side table before the scan so even a failed scan can
	// still name the newest allocated pair.
	std::vector<Slot> copies;
	uint32_t          last_sampled_pending = kInvalid;
	{
		std::scoped_lock lock(state.mutex);
		copies.assign(state.slots.begin(), state.slots.end());
		// Sample() leaves this untouched when its own scan fails, so it is
		// the last pair a successful scan saw as begun-but-unfinished.
		last_sampled_pending = state.pending_pair;
	}
	const auto describe_pair = [&](uint32_t pair) {
		const Slot& slot = copies[pair % kSlots];
		return slot.seq == pair ? Describe(slot) : std::string("<slot overwritten>");
	};
	if (!ok) {
		// WEDGE-ATTR: keep the attribution greppable even when the query
		// pool cannot be read after device loss. The newest allocated pair
		// is a best-effort hint only -- the record thread runs ahead of the
		// GPU, so it may not be the executing op.
		const uint32_t newest = last == 0 ? kInvalid : last - 1u;
		std::fputs("[kyty-op-ts] wedge candidate: unavailable (query scan failed at device loss)", out);
		if (last_sampled_pending != kInvalid) {
			std::fprintf(out, "; last sampled pending pair=%u %s", last_sampled_pending,
			             describe_pair(last_sampled_pending).c_str());
		}
		if (newest != kInvalid) {
			std::fprintf(out, "; newest allocated pair=%u %s (may be ahead of the GPU)", newest,
			             describe_pair(newest).c_str());
		}
		std::fputc('\n', out);
		return;
	}
	uint32_t pending = kInvalid;
	uint32_t resolved_before = kInvalid;
	for (uint32_t i = 0; i < pairs; ++i) {
		const bool start_ready = results[size_t {i} * 4u + 1u] != 0;
		const bool end_ready   = results[size_t {i} * 4u + 3u] != 0;
		if (start_ready && end_ready) {
			resolved_before = first + i;
		} else if (start_ready && !end_ready && pending == kInvalid) {
			pending = first + i;
			break;
		}
	}
	if (pending != kInvalid) {
		std::fprintf(out, "op-ts: FIRST PENDING (likely executing/wedged) pair=%u %s\n", pending,
		             describe_pair(pending).c_str());
		// WEDGE-ATTR: same prefix as the sampler's stderr line so one
		// `[kyty-op-ts] wedge` grep finds the attribution in either log.
		std::fprintf(out, "[kyty-op-ts] wedge candidate: pair %u (%s) start resolved, end pending at device-loss dump\n",
		             pending, describe_pair(pending).c_str());
	} else {
		std::fputs("op-ts: no pending pair in scan window\n", out);
	}
	if (resolved_before != kInvalid) {
		std::fprintf(out, "op-ts: last resolved pair=%u %s\n", resolved_before,
		             describe_pair(resolved_before).c_str());
	}
	for (uint32_t back = 1; back <= 4; ++back) {
		if (pending == kInvalid || pending < back || pending - back < first) break;
		const uint32_t pair = pending - back;
		std::fprintf(out, "op-ts: before pending pair=%u %s\n", pair, describe_pair(pair).c_str());
	}
}

}  // namespace Libs::Graphics::OpTimestamps
