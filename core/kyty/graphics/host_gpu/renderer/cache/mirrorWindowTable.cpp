#include "graphics/host_gpu/renderer/cache/mirrorWindowTable.h"

#include <algorithm>
#include <atomic>
#include <utility>

namespace Libs::Graphics {

MirrorWindowTable::MirrorWindowTable(uint64_t span, uint64_t capacity):
    m_span(span), m_capacity(capacity),
    m_windows(span / WindowSize + (span % WindowSize != 0)),
    m_guest_windows(capacity / WindowSize + (capacity % WindowSize != 0)),
    m_pinned(m_windows.size()), m_pin_tick(m_windows.size()), m_pin_protected(m_windows.size()) {}

uint64_t MirrorWindowTable::Offset(uint64_t relative) const noexcept {
	if (relative >= m_span) return UINT64_MAX;
	// atomic_ref<const T> is accepted by libstdc++ but rejected by libc++; the
	// const_cast only performs a load, the cells are never mutated through it.
	const auto entry = std::atomic_ref<uint32_t>(const_cast<uint32_t&>(m_windows[relative >> WindowBits])).load(std::memory_order_acquire);
	if (entry == 0) return UINT64_MAX;
	const auto offset = (uint64_t{entry - 1} << WindowBits) + (relative & (WindowSize - 1));
	return offset < m_capacity ? offset : UINT64_MAX;
}

uint64_t MirrorWindowTable::GuestOffset(uint64_t offset) const noexcept {
	if (offset >= m_capacity) return UINT64_MAX;
	const auto entry = std::atomic_ref<uint32_t>(const_cast<uint32_t&>(m_guest_windows[offset >> WindowBits])).load(std::memory_order_acquire);
	if (entry == 0) return UINT64_MAX;
	const auto relative = (uint64_t{entry - 1} << WindowBits) + (offset & (WindowSize - 1));
	return relative < m_span ? relative : UINT64_MAX;
}

bool MirrorWindowTable::Pinned(uint64_t relative) const noexcept {
	return relative < m_span &&
	       std::atomic_ref<uint8_t>(const_cast<uint8_t&>(m_pinned[relative >> WindowBits])).load(std::memory_order_acquire) != 0;
}

uint64_t MirrorWindowTable::PinTick(uint64_t relative) const noexcept {
	if (relative >= m_span) return 0;
	std::lock_guard lock(m_mutex);
	return m_pin_tick[relative >> WindowBits];
}

void MirrorWindowTable::PinLocked(uint64_t relative, uint64_t size, uint64_t tick) {
	if (size == 0 || relative >= m_span || size > m_span - relative) return;
	const uint32_t first = relative >> WindowBits;
	const uint32_t last  = (relative + size - 1) >> WindowBits;
	for (auto window = first; window <= last; ++window) {
		// A pin only protects a window that actually owns a slot; an unmapped window is placed afresh anyway.
		if (m_windows[window] == 0) continue;
		if (tick == 0) {
			// Legacy/permanent pin: protected until an explicit Unpin()/Free(), not retired by the timeline.
			std::atomic_ref<uint8_t>(m_pinned[window]).store(1, std::memory_order_release);
			m_pin_tick[window]      = 0;
			m_pin_protected[window] = UINT64_MAX;
			continue;
		}
		if (m_pin_tick[window] < tick) {
			m_pin_tick[window] = tick;
			m_pin_records[tick].push_back(window);
		}
		// A pin for a tick that has already been submitted protects the window now. A pin for the still-recording
		// tick is only recorded: the GPU has not seen it yet, so admission may repack the window.
		if (tick <= m_submitted_tick) {
			std::atomic_ref<uint8_t>(m_pinned[window]).store(1, std::memory_order_release);
			if (m_pin_protected[window] != UINT64_MAX && m_pin_protected[window] < tick) {
				m_pin_protected[window] = tick;
			}
		}
	}
}

void MirrorWindowTable::Pin(uint64_t relative, uint64_t size) {
	std::lock_guard lock(m_mutex);
	PinLocked(relative, size, 0);
}

void MirrorWindowTable::PinUntil(uint64_t relative, uint64_t size, uint64_t tick) {
	std::lock_guard lock(m_mutex);
	PinLocked(relative, size, tick);
}

void MirrorWindowTable::RetirePins(uint64_t completed_tick) {
	std::lock_guard lock(m_mutex);
	for (auto record = m_pin_records.begin(); record != m_pin_records.end() && record->first <= completed_tick;) {
		for (const auto window: record->second) {
			if (window >= m_pin_protected.size() || m_pin_protected[window] == UINT64_MAX) continue;
			if (m_pin_protected[window] == 0 || m_pin_protected[window] > completed_tick) continue;
			std::atomic_ref<uint8_t>(m_pinned[window]).store(0, std::memory_order_release);
			m_pin_protected[window] = 0;
		}
		record = m_pin_records.erase(record);
	}
}

void MirrorWindowTable::ReleasePendingPins(uint64_t submitted_tick) {
	std::lock_guard lock(m_mutex);
	if (submitted_tick <= m_submitted_tick) return;
	const auto previous = m_submitted_tick;
	m_submitted_tick = submitted_tick;
	// Pins between the old and new submitted tick become in-flight protection. Pins beyond it stay pending and
	// deliberately do not protect the window, so the current, still-recording admission can repack them.
	for (auto record = m_pin_records.upper_bound(previous);
	     record != m_pin_records.end() && record->first <= submitted_tick; ++record) {
		for (const auto window: record->second) {
			if (window >= m_pin_tick.size() || m_windows[window] == 0 || m_pin_tick[window] < record->first) continue;
			std::atomic_ref<uint8_t>(m_pinned[window]).store(1, std::memory_order_release);
			if (m_pin_protected[window] != UINT64_MAX && m_pin_protected[window] < record->first) {
				m_pin_protected[window] = record->first;
			}
		}
	}
}

void MirrorWindowTable::Unpin(uint64_t relative) {
	if (relative >= m_span) return;
	std::lock_guard lock(m_mutex);
	const auto window = relative >> WindowBits;
	std::atomic_ref<uint8_t>(m_pinned[window]).store(0, std::memory_order_release);
	m_pin_tick[window]      = 0;
	m_pin_protected[window] = 0;
}

MirrorWindowTable::Occupancy MirrorWindowTable::Counts() const {
	std::lock_guard lock(m_mutex);
	Occupancy counts;
	counts.slots = static_cast<uint32_t>(m_guest_windows.size());
	for (const auto entry: m_windows) {
		if (entry == 0) continue;
		++counts.used;
	}
	for (size_t window = 0; window < m_pinned.size(); ++window) {
		if (m_windows[window] != 0 && m_pinned[window] != 0) ++counts.pinned;
	}
	return counts;
}

void MirrorWindowTable::Free(uint64_t relative) {
	if (relative >= m_span) return;
	std::lock_guard lock(m_mutex);
	auto& window = m_windows[relative >> WindowBits];
	const auto entry = window;
	if (entry == 0) return;
	std::atomic_ref<uint8_t>(m_pinned[relative >> WindowBits]).store(0, std::memory_order_release);
	m_pin_tick[relative >> WindowBits]      = 0;
	m_pin_protected[relative >> WindowBits] = 0;
	std::atomic_ref<uint32_t>(window).store(0, std::memory_order_release);
	std::atomic_ref<uint32_t>(m_guest_windows[entry - 1]).store(0, std::memory_order_release);
}

bool MirrorWindowTable::PlanReclaim(uint64_t relative, uint64_t size, std::vector<uint32_t>* windows,
                                    const Resident& resident) const {
	if (windows == nullptr) return false;
	windows->clear();
	if (size == 0 || relative >= m_span || size > m_span - relative || size > m_capacity) return false;
	const uint32_t first = relative >> WindowBits;
	const uint32_t last = (relative + (size - 1)) >> WindowBits;
	const uint32_t count = last - first + 1;
	if (count > m_guest_windows.size()) return false;

	std::lock_guard lock(m_mutex);
	const uint32_t slots = static_cast<uint32_t>(m_guest_windows.size());
	const uint64_t low = relative & (WindowSize - 1);
	const auto inside = [&](uint32_t window) { return window - first < count; };
	const auto add = [](std::vector<uint32_t>& victims, uint32_t window) {
		if (std::find(victims.begin(), victims.end(), window) == victims.end()) victims.push_back(window);
	};
	const auto consider = [&](uint32_t base, std::vector<uint32_t>& victims) {
		victims.clear();
		if ((uint64_t {base} << WindowBits) + low > m_capacity - size) return false;
		for (uint32_t n = 0; n < count; ++n) {
			const auto holder = m_guest_windows[base + n];
			if (holder == 0) continue;
			const auto window = holder - 1;
			if (inside(window)) continue;
			// Outside pinned windows are genuinely in flight and can never be part of this admission.
			if (m_pinned[window] != 0) return false;
			add(victims, window);
		}
		for (uint32_t n = 0; n < count; ++n) {
			const auto entry = m_windows[first + n];
			if (entry == 0 || entry - 1 == base + n) continue;
			// Pinned windows of the requested range are also genuinely in flight. A scattered pinned range cannot
			// be repacked until its submission retires and RetirePins() clears these bits.
			if (m_pinned[first + n] != 0) return false;
			// An unpinned window may still own blocks. Map would move only its slot translation, so ask the caller
			// to unbind it first when it still has residency.
			if (resident && resident(first + n)) add(victims, first + n);
		}
		return true;
	};

	std::vector<uint32_t> best;
	for (uint32_t base = 0; base <= slots - count; ++base) {
		std::vector<uint32_t> victims;
		if (!consider(base, victims)) continue;
		// No victims means Map() could have placed the range without reclamation; do not plan needless work.
		if (victims.empty()) continue;
		if (best.empty() || victims.size() < best.size()) best.swap(victims);
	}
	if (best.empty()) return false;
	windows->swap(best);
	return true;
}

bool MirrorWindowTable::Map(uint64_t relative, uint64_t size, bool pin, std::vector<Move>* moves,
                            std::vector<uint32_t>* dropped, const Droppable& droppable, uint64_t pin_tick) {
	if (size == 0 || relative >= m_span || size > m_span - relative || size > m_capacity) return false;
	const uint32_t first = relative >> WindowBits;
	const uint32_t last = (relative + (size - 1)) >> WindowBits;
	if (first == last && Offset(relative) <= m_capacity - size && (!pin || Pinned(relative))) {
		if (pin) PinUntil(relative, size, pin_tick);
		return true;
	}
	const uint32_t count = last - first + 1;
	if (count > m_guest_windows.size()) return false;
	const uint64_t low = relative & (WindowSize - 1);

	std::lock_guard lock(m_mutex);
	if (!Place(first, count, low, size) && !Relocate(first, count, low, size, moves, dropped, droppable)) return false;
	if (pin) PinLocked(relative, size, pin_tick);
	return true;
}

bool MirrorWindowTable::Place(uint32_t first, uint32_t count, uint64_t low, uint64_t size) {
	const uint32_t last = first + count - 1;
	const uint32_t slots = m_guest_windows.size();
	const auto fits = [&](uint32_t slot) {
		if (slot > slots - count || ((uint64_t{slot} << WindowBits) + low) > m_capacity - size) return false;
		for (uint32_t n = 0; n < count; ++n) {
			if (m_guest_windows[slot + n] != 0 && m_guest_windows[slot + n] != first + n + 1) return false;
		}
		return true;
	};
	uint32_t slot = first % slots;
	bool anchored = false;
	for (uint32_t n = 0; n < count; ++n) {
		const auto entry = m_windows[first + n];
		if (entry == 0) continue;
		if (entry <= n || (anchored && entry - 1 - n != slot)) return false;
		slot = entry - 1 - n;
		anchored = true;
	}
	if (!anchored) {
		if (first > 0 && m_windows[first - 1] != 0 && fits(m_windows[first - 1])) {
			slot = m_windows[first - 1];
		} else if (last + 1 < m_windows.size() && m_windows[last + 1] > count && fits(m_windows[last + 1] - count - 1)) {
			slot = m_windows[last + 1] - count - 1;
		}
		if (!fits(slot)) {
			for (slot = 0; slot <= slots - count && !fits(slot); ++slot) {}
		}
	}
	if (!fits(slot)) return false;
	for (uint32_t n = 0; n < count; ++n) {
		if (m_windows[first + n] != 0) continue;
		std::atomic_ref<uint32_t>(m_guest_windows[slot + n]).store(first + n + 1, std::memory_order_release);
		std::atomic_ref<uint32_t>(m_windows[first + n]).store(slot + n + 1, std::memory_order_release);
	}
	return true;
}

bool MirrorWindowTable::Relocate(uint32_t first, uint32_t count, uint64_t low, uint64_t size, std::vector<Move>* moves,
                                 std::vector<uint32_t>* dropped, const Droppable& droppable) {
	const uint32_t last = first + count - 1;
	const uint32_t slots = m_guest_windows.size();
	const auto inside = [&](uint32_t window) { return window - first < count; };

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
	const auto usable = [&](uint32_t base, bool evict, bool drop) {
		if (base > slots - count || (uint64_t{base} << WindowBits) + low > m_capacity - size) return false;
		if (droppable) {
			for (uint32_t n = 0; n < count; ++n) {
				const auto entry = m_windows[first + n];
				if (entry == 0 || entry - 1 == base + n) continue;
				if (!droppable(first + n)) return false;
			}
		}
		uint32_t available = free_slots;
		uint32_t evictees = 0;
		for (uint32_t n = 0; n < count; ++n) {
			const auto holder = m_guest_windows[base + n];
			if (holder == 0) {
				--available;
			} else if (!inside(holder - 1)) {
				const auto window = holder - 1;
				// A window with GPU work can never leave the target slots. When the caller supplies a reclaim
				// predicate, it also gates moves: only a window with no residency and no queued unbind may move.
				if (m_pinned[window] != 0) return false;
				if (!evict && !drop) return false;
				if (droppable && !droppable(window)) return false;
				if (drop && !droppable) return false;
				++evictees;
			}
		}
		// Dropping evictees needs no parking space; moving them needs a free slot or a slot this range vacates.
		if (drop) return true;
		for (uint32_t n = 0; evictees != 0 && n < count; ++n) {
			const auto entry = m_windows[first + n];
			if (entry != 0 && entry - 1 - base >= count) ++available;
		}
		return evictees <= available;
	};

	uint32_t base = 0;
	bool found = false;
	bool dropping = false;
	if (anchored) {
		base = anchor;
		found = usable(base, true, false);
		if (!found && droppable) {
			found = usable(base, false, true);
			dropping = found;
		}
	} else {
		std::vector<uint32_t> candidates;
		for (uint32_t n = 0; n < count; ++n) {
			if (m_windows[first + n] > n) candidates.push_back(m_windows[first + n] - 1 - n);
		}
		if (first > 0 && m_windows[first - 1] != 0) candidates.push_back(m_windows[first - 1]);
		if (last + 1 < m_windows.size() && m_windows[last + 1] > count) candidates.push_back(m_windows[last + 1] - count - 1);
		candidates.push_back(first % slots);
		for (const bool evict: {false, true}) {
			for (const auto candidate: candidates) {
				if (usable(candidate, evict, false)) {
					base = candidate;
					found = true;
					break;
				}
			}
			for (uint32_t candidate = 0; !found && candidate <= slots - count; ++candidate) {
				if (usable(candidate, evict, false)) {
					base = candidate;
					found = true;
				}
			}
			if (found) break;
		}
		// A full table has no free slot to park unpinned evictees. Drop them instead when the caller confirms
		// their mirror blocks are gone, so a contiguous range can still be admitted and re-bound on next use.
		if (!found && droppable) {
			for (const auto candidate: candidates) {
				if (usable(candidate, false, true)) {
					base = candidate;
					found = true;
					break;
				}
			}
			for (uint32_t candidate = 0; !found && candidate <= slots - count; ++candidate) {
				if (usable(candidate, false, true)) {
					base = candidate;
					found = true;
				}
			}
			dropping = found;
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
	if (!dropping) {
		for (auto& [window, to]: evicted) {
			const auto lower = window > 0 ? destination(window - 1) : UINT32_MAX;
			const auto upper = window + 1 < m_windows.size() ? destination(window + 1) : UINT32_MAX;
			if (lower != UINT32_MAX && open(lower + 1)) {
				to = lower + 1;
			} else if (upper != UINT32_MAX && upper != 0 && open(upper - 1)) {
				to = upper - 1;
			} else if (open(window % slots)) {
				to = window % slots;
			} else {
				for (uint32_t slot = 0; slot < slots && to == UINT32_MAX; ++slot) {
					if (open(slot)) to = slot;
				}
			}
			if (to != UINT32_MAX) continue;
			// Parking was refused: fall back to dropping every evictee if the caller allows it.
			if (!droppable) return false;
			for (const auto& [other, unused]: evicted) {
				if (!droppable(other)) return false;
			}
			dropping = true;
			break;
		}
	}

	if (dropping) {
		for (const auto& [window, to]: evicted) {
			const auto entry = m_windows[window];
			if (entry == 0) continue;
			const auto slot = entry - 1;
			std::atomic_ref<uint32_t>(m_guest_windows[slot]).store(0, std::memory_order_release);
			std::atomic_ref<uint8_t>(m_pinned[window]).store(0, std::memory_order_release);
			std::atomic_ref<uint32_t>(m_windows[window]).store(0, std::memory_order_release);
			if (dropped != nullptr) dropped->push_back(window);
		}
	}
	for (uint32_t n = 0; n < count; ++n) {
		const auto entry = m_windows[first + n];
		if (entry != 0 && entry - 1 != base + n) std::atomic_ref<uint32_t>(m_guest_windows[entry - 1]).store(0, std::memory_order_release);
	}
	for (uint32_t n = 0; n < count; ++n) {
		std::atomic_ref<uint32_t>(m_guest_windows[base + n]).store(first + n + 1, std::memory_order_release);
	}
	if (!dropping) {
		for (const auto& [window, to]: evicted) {
			std::atomic_ref<uint32_t>(m_guest_windows[to]).store(window + 1, std::memory_order_release);
		}
	}
	for (uint32_t n = 0; n < count; ++n) {
		const auto entry = m_windows[first + n];
		if (entry == base + n + 1) continue;
		if (entry != 0 && moves != nullptr) moves->push_back({first + n, entry - 1, base + n});
		std::atomic_ref<uint32_t>(m_windows[first + n]).store(base + n + 1, std::memory_order_release);
	}
	if (!dropping) {
		for (const auto& [window, to]: evicted) {
			if (moves != nullptr) moves->push_back({window, m_windows[window] - 1, to});
			std::atomic_ref<uint32_t>(m_windows[window]).store(to + 1, std::memory_order_release);
		}
	}
	return true;
}

}
