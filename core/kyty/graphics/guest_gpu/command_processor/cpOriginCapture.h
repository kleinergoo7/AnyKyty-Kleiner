#pragma once

#include "common/logging/log.h"
#include "graphics/guest_gpu/command_processor/computeDispatchOrigin.h"

#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <set>
#include <span>
#include <string_view>
#include <tuple>

// Host draw-origin capture, defined in KytyShim/src/EntryGpu.cpp next to the
// compute/submit origin rings (DRAW_ORIGINS.md §3 contract). Declared here
// because the ring owner exports no header; the definition has external
// linkage and is linked into both the native driver and kyty_gpu_dll.
namespace KytyShim::Entry {

std::uint64_t CaptureDrawOrigin(std::span<const std::uint32_t> packet);

} // namespace KytyShim::Entry

namespace Libs::Graphics::CpOriginCapture {

// Logging-only CP-resolution capture (P3-B). Frozen-path discipline: every
// entry point first checks a cached env bool, and when the gate is off the
// call is a single cached comparison -- no ring lookup, no counter, no log.
// When on, capture is exact-match (address+count+words, inside the rings);
// a miss yields caller 0 and is counted, never guessed at.

inline bool DrawEnabled() {
	static const bool enabled = [] {
		const auto* value = std::getenv("KYTY_DRAW_ORIGINS");
		return value != nullptr && std::string_view(value) == "1";
	}();
	return enabled;
}

inline std::atomic<uint64_t> g_draw_matched {0};
inline std::atomic<uint64_t> g_draw_unmatched {0};
inline std::atomic<uint64_t> g_compute_matched {0};
inline std::atomic<uint64_t> g_compute_unmatched {0};
inline std::atomic<uint64_t> g_total {0};

inline std::mutex                                       g_seen_mutex;
inline std::set<std::tuple<uint64_t, uint64_t, uint64_t>> g_draw_seen;    // (caller, cmd_id, size)
inline std::set<std::pair<uint64_t, uint64_t>>          g_compute_seen; // (caller, shader)

inline void MaybeLogSummary(uint64_t total) {
	if (total != 1000) {
		return;
	}
	LOGF("[cp-origin] summary after 1000 captures: draw matched=%" PRIu64 " unmatched=%" PRIu64
	     " compute matched=%" PRIu64 " unmatched=%" PRIu64 "\n",
	     g_draw_matched.load(std::memory_order_relaxed), g_draw_unmatched.load(std::memory_order_relaxed),
	     g_compute_matched.load(std::memory_order_relaxed), g_compute_unmatched.load(std::memory_order_relaxed));
}

inline void NoteDraw(std::span<const uint32_t> packet, uint32_t cmd_id) {
	if (!DrawEnabled()) {
		return;
	}
	const uint64_t caller = KytyShim::Entry::CaptureDrawOrigin(packet);
	const uint64_t total  = g_total.fetch_add(1, std::memory_order_relaxed) + 1;
	if (caller == 0) {
		g_draw_unmatched.fetch_add(1, std::memory_order_relaxed);
		MaybeLogSummary(total);
		return;
	}
	g_draw_matched.fetch_add(1, std::memory_order_relaxed);
	{
		std::lock_guard lock(g_seen_mutex);
		if (g_draw_seen.emplace(caller, cmd_id, static_cast<uint64_t>(packet.size())).second) {
			LOGF("[cp-origin] draw cmd=0x%08" PRIx32 " size=%" PRIu64 " caller=0x%" PRIx64 "\n", cmd_id,
			     static_cast<uint64_t>(packet.size()), caller);
		}
	}
	MaybeLogSummary(total);
}

inline void NoteCompute(std::span<const uint32_t> packet, uint32_t cmd_id, uint64_t shader) {
	if (!ComputeDispatchTrace::Enabled()) {
		return;
	}
	// Read-only second lookup at CP resolution; the authoritative capture for
	// breadcrumbs still happens in graphicsRun DispatchDirect/DispatchIndirect.
	const uint64_t caller = ComputeDispatchTrace::Capture(packet, 0).caller_return;
	const uint64_t total  = g_total.fetch_add(1, std::memory_order_relaxed) + 1;
	if (caller == 0) {
		g_compute_unmatched.fetch_add(1, std::memory_order_relaxed);
		MaybeLogSummary(total);
		return;
	}
	g_compute_matched.fetch_add(1, std::memory_order_relaxed);
	{
		std::lock_guard lock(g_seen_mutex);
		if (g_compute_seen.emplace(caller, shader).second) {
			LOGF("[cp-origin] compute cmd=0x%08" PRIx32 " shader=0x%" PRIx64 " caller=0x%" PRIx64 "\n", cmd_id,
			     shader, caller);
		}
	}
	MaybeLogSummary(total);
}

} // namespace Libs::Graphics::CpOriginCapture
