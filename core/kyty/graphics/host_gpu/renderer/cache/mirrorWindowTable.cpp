#include "graphics/host_gpu/renderer/cache/mirrorWindowTable.h"

#include <atomic>
#include <utility>

namespace Libs::Graphics {

MirrorWindowTable::MirrorWindowTable(uint64_t span, uint64_t capacity):
    m_span(span), m_capacity(capacity),
    m_windows(span / WindowSize + (span % WindowSize != 0)),
    m_guest_windows(capacity / WindowSize + (capacity % WindowSize != 0)),
    m_pinned(m_windows.size()) {}

uint64_t MirrorWindowTable::Offset(uint64_t relative) const noexcept {
	if (relative >= m_span) return UINT64_MAX;
	const auto entry = std::atomic_ref<const uint32_t>(m_windows[relative >> WindowBits]).load(std::memory_order_acquire);
	if (entry == 0) return UINT64_MAX;
	const auto offset = (uint64_t{entry - 1} << WindowBits) + (relative & (WindowSize - 1));
	return offset < m_capacity ? offset : UINT64_MAX;
}

uint64_t MirrorWindowTable::GuestOffset(uint64_t offset) const noexcept {
	if (offset >= m_capacity) return UINT64_MAX;
	const auto entry = std::atomic_ref<const uint32_t>(m_guest_windows[offset >> WindowBits]).load(std::memory_order_acquire);
	if (entry == 0) return UINT64_MAX;
	const auto relative = (uint64_t{entry - 1} << WindowBits) + (offset & (WindowSize - 1));
	return relative < m_span ? relative : UINT64_MAX;
}

bool MirrorWindowTable::Pinned(uint64_t relative) const noexcept {
	return relative < m_span &&
	       std::atomic_ref<const uint8_t>(m_pinned[relative >> WindowBits]).load(std::memory_order_acquire) != 0;
}

MirrorWindowTable::Refusal MirrorWindowTable::Explain(uint64_t relative, uint64_t size) {
	Refusal refusal;
	if (size == 0 || relative >= m_span || size > m_span - relative) return refusal;
	const uint32_t first = relative >> WindowBits;
	const uint32_t count = ((relative + (size - 1)) >> WindowBits) - first + 1;
	const uint32_t slots = m_guest_windows.size();
	if (count > slots || size > m_capacity) return refusal;
	std::lock_guard lock(m_mutex);
	uint32_t anchor = UINT32_MAX;
	for (uint32_t n = 0; n < count; ++n) {
		const auto entry = m_windows[first + n];
		if (entry == 0 || m_pinned[first + n] == 0) continue;
		if (anchor == UINT32_MAX) {
			refusal.window = first + n;
			refusal.slot   = entry - 1;
			if (entry <= n) return refusal;
			anchor = entry - 1 - n;
		} else if (entry <= n || entry - 1 - n != anchor) {
			refusal.other      = first + n;
			refusal.other_slot = entry - 1;
			return refusal;
		}
	}
	if (anchor == UINT32_MAX) return refusal;
	const uint64_t low = relative & (WindowSize - 1);
	if (anchor > slots - count || (uint64_t{anchor} << WindowBits) + low > m_capacity - size) return refusal;
	for (uint32_t n = 0; n < count; ++n) {
		const auto holder = m_guest_windows[anchor + n];
		if (holder != 0 && holder - 1 - first >= count && m_pinned[holder - 1] != 0) {
			refusal.window     = first + n;
			refusal.slot       = anchor + n;
			refusal.other      = holder - 1;
			refusal.other_slot = anchor + n;
			return refusal;
		}
	}
	refusal.window = UINT32_MAX;
	return refusal;
}

void MirrorWindowTable::Free(uint64_t relative) {
	if (relative >= m_span) return;
	std::lock_guard lock(m_mutex);
	auto& window = m_windows[relative >> WindowBits];
	const auto entry = window;
	if (entry == 0) return;
	std::atomic_ref<uint8_t>(m_pinned[relative >> WindowBits]).store(0, std::memory_order_release);
	std::atomic_ref<uint32_t>(window).store(0, std::memory_order_release);
	std::atomic_ref<uint32_t>(m_guest_windows[entry - 1]).store(0, std::memory_order_release);
}

bool MirrorWindowTable::Map(uint64_t relative, uint64_t size, bool pin, std::vector<Move>* moves) {
	if (size == 0 || relative >= m_span || size > m_span - relative || size > m_capacity) return false;
	const uint32_t first = relative >> WindowBits;
	const uint32_t last = (relative + (size - 1)) >> WindowBits;
	if (first == last && Offset(relative) <= m_capacity - size && (!pin || Pinned(relative))) return true;
	const uint32_t count = last - first + 1;
	if (count > m_guest_windows.size()) return false;
	const uint64_t low = relative & (WindowSize - 1);

	std::lock_guard lock(m_mutex);
	if (Placed(first, count, low, size)) return true;
	if (!Settle(first, count, low, size, pin, moves)) return false;
	for (uint32_t n = 0; pin && n < count; ++n) {
		if (m_pinned[first + n] == 0) std::atomic_ref<uint8_t>(m_pinned[first + n]).store(1, std::memory_order_release);
	}
	return true;
}

bool MirrorWindowTable::Placed(uint32_t first, uint32_t count, uint64_t low, uint64_t size) const {
	const auto entry = m_windows[first];
	if (entry == 0) return false;
	const uint32_t anchor = entry - 1;
	if ((uint64_t{anchor} << WindowBits) + low > m_capacity - size) return false;
	for (uint32_t n = 0; n < count; ++n) {
		if (m_pinned[first + n] == 0 || m_windows[first + n] != anchor + n + 1 ||
		    m_guest_windows[anchor + n] != first + n + 1) {
			return false;
		}
	}
	return true;
}

bool MirrorWindowTable::Settle(uint32_t first, uint32_t count, uint64_t low, uint64_t size, bool pin, std::vector<Move>* moves) {
	const uint32_t last = first + count - 1;
	const uint32_t slots = m_guest_windows.size();
	const auto inside = [&](uint32_t window) { return window - first < count; };
	const auto home = [&](uint32_t window) { return window % slots; };

	bool anchored = false;
	uint32_t anchor = 0;
	for (uint32_t n = 0; n < count; ++n) {
		const auto entry = m_windows[first + n];
		if (entry == 0 || m_pinned[first + n] == 0) continue;
		if (entry <= n || (anchored && entry - 1 - n != anchor)) return false;
		anchor = entry - 1 - n;
		anchored = true;
	}

	uint32_t free_slots = 0;
	for (const auto holder: m_guest_windows) free_slots += holder == 0 ? 1 : 0;
	enum class Evict { None, Squatters, Idle };
	const auto usable = [&](uint32_t base, Evict evict) {
		if (base > slots - count || (uint64_t{base} << WindowBits) + low > m_capacity - size) return false;
		uint32_t available = free_slots;
		uint32_t evictees = 0;
		for (uint32_t n = 0; n < count; ++n) {
			const auto holder = m_guest_windows[base + n];
			if (holder == 0) {
				--available;
			} else if (!inside(holder - 1)) {
				if (evict == Evict::None || m_pinned[holder - 1] != 0) return false;
				if (evict == Evict::Squatters && home(holder - 1) == base + n) return false;
				++evictees;
			}
		}
		for (uint32_t n = 0; evictees != 0 && n < count; ++n) {
			const auto entry = m_windows[first + n];
			if (entry != 0 && entry - 1 - base >= count) ++available;
		}
		return evictees <= available;
	};

	uint32_t base = 0;
	bool found = false;
	const auto attempt = [&](uint32_t candidate, Evict evict) {
		if (!found && usable(candidate, evict)) {
			base = candidate;
			found = true;
		}
	};
	if (anchored) {
		attempt(anchor, Evict::Idle);
	} else {
		const auto displaced = [&](uint32_t window) {
			return m_windows[window] != 0 && m_pinned[window] != 0 && m_windows[window] - 1 != home(window);
		};
		if (first > 0 && displaced(first - 1)) attempt(m_windows[first - 1], Evict::Idle);
		if (last + 1 < m_windows.size() && displaced(last + 1) && m_windows[last + 1] > count) {
			attempt(m_windows[last + 1] - count - 1, Evict::Idle);
		}
		attempt(home(first), pin ? Evict::Idle : Evict::Squatters);
		std::vector<uint32_t> candidates;
		for (uint32_t n = 0; n < count; ++n) {
			if (m_windows[first + n] > n) candidates.push_back(m_windows[first + n] - 1 - n);
		}
		if (first > 0 && m_windows[first - 1] != 0) candidates.push_back(m_windows[first - 1]);
		if (last + 1 < m_windows.size() && m_windows[last + 1] > count) candidates.push_back(m_windows[last + 1] - count - 1);
		candidates.push_back(home(first));
		for (const auto evict: {Evict::None, Evict::Idle}) {
			for (const auto candidate: candidates) attempt(candidate, evict);
			for (uint32_t candidate = 0; !found && candidate <= slots - count; ++candidate) attempt(candidate, evict);
		}
	}
	if (!found) return false;

	std::vector<std::pair<uint32_t, uint32_t>> evicted;
	for (uint32_t n = 0; n < count; ++n) {
		const auto holder = m_guest_windows[base + n];
		if (holder != 0 && !inside(holder - 1)) evicted.emplace_back(holder - 1, UINT32_MAX);
	}
	const auto open = [&](uint32_t slot) {
		if (slot >= slots || slot - base < count) return false;
		const auto holder = m_guest_windows[slot];
		if (holder != 0 && !inside(holder - 1)) return false;
		for (const auto& [window, to]: evicted) {
			if (to == slot) return false;
		}
		return true;
	};
	const auto destination = [&](uint32_t window) {
		if (inside(window)) return base + (window - first);
		for (const auto& [other, to]: evicted) {
			if (other == window) return to;
		}
		return m_windows[window] - 1;
	};
	for (auto& [window, to]: evicted) {
		const auto lower = window > 0 ? destination(window - 1) : UINT32_MAX;
		const auto upper = window + 1 < m_windows.size() ? destination(window + 1) : UINT32_MAX;
		if (open(home(window))) {
			to = home(window);
		} else if (lower != UINT32_MAX && open(lower + 1)) {
			to = lower + 1;
		} else if (upper != UINT32_MAX && upper != 0 && open(upper - 1)) {
			to = upper - 1;
		} else {
			for (uint32_t slot = 0; slot < slots && to == UINT32_MAX; ++slot) {
				if (open(slot)) to = slot;
			}
		}
		if (to == UINT32_MAX) return false;
	}

	for (uint32_t n = 0; n < count; ++n) {
		const auto entry = m_windows[first + n];
		if (entry != 0 && entry - 1 != base + n) std::atomic_ref<uint32_t>(m_guest_windows[entry - 1]).store(0, std::memory_order_release);
	}
	for (uint32_t n = 0; n < count; ++n) {
		std::atomic_ref<uint32_t>(m_guest_windows[base + n]).store(first + n + 1, std::memory_order_release);
	}
	for (const auto& [window, to]: evicted) {
		std::atomic_ref<uint32_t>(m_guest_windows[to]).store(window + 1, std::memory_order_release);
	}
	for (uint32_t n = 0; n < count; ++n) {
		const auto entry = m_windows[first + n];
		if (entry == base + n + 1) continue;
		if (entry != 0 && moves != nullptr) moves->push_back({first + n, entry - 1, base + n});
		std::atomic_ref<uint32_t>(m_windows[first + n]).store(base + n + 1, std::memory_order_release);
	}
	for (const auto& [window, to]: evicted) {
		if (moves != nullptr) moves->push_back({window, m_windows[window] - 1, to});
		std::atomic_ref<uint32_t>(m_windows[window]).store(to + 1, std::memory_order_release);
	}
	return true;
}

}
