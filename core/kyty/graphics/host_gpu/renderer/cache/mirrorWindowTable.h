#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <vector>

namespace Libs::Graphics {

class MirrorWindowTable {
public:
	static constexpr uint32_t WindowBits = 24;
	static constexpr uint64_t WindowSize = uint64_t{1} << WindowBits;

	struct Move {
		uint32_t window = 0;
		uint32_t from   = 0;
		uint32_t to     = 0;
	};

	// A guest window may only be dropped when the caller confirms that its mirror blocks are no longer resident.
	// Dropping is the last resort when the table has no free slot to park an unpinned window.
	using Droppable = std::function<bool(uint32_t)>;
	// True when the window still owns mirror blocks that cannot move without an unbind, even if its submission
	// pin has retired. PlanReclaim uses this to include only those requested windows that must be evicted first.
	using Resident = std::function<bool(uint32_t)>;

	struct Occupancy {
		uint32_t slots  = 0;
		uint32_t used   = 0;
		uint32_t pinned = 0;
	};

	MirrorWindowTable(uint64_t span, uint64_t capacity);
	// `moves` receives unpinned windows that were parked in another slot. `dropped` receives unpinned windows
	// that had to be dropped, and only when `droppable` returns true for them. Without a `droppable` predicate a
	// full table is refused exactly as before. `pin_tick` scopes the pin to a submission: a non-zero tick is
	// retired by RetirePins(); zero keeps the pin until an explicit Unpin()/Free().
	[[nodiscard]] bool Map(uint64_t relative, uint64_t size, bool pin = false, std::vector<Move>* moves = nullptr,
	                       std::vector<uint32_t>* dropped = nullptr, const Droppable& droppable = {},
	                       uint64_t pin_tick = 0);
	// Plans a last-resort reclamation when Map() cannot place a range even by dropping non-resident windows.
	// It returns the guest windows whose slots would have to be vacated; it never changes the table, so the
	// caller can unbind those windows' blocks and wait for the sparse-unbind fence before retrying Map().
	// Pinned windows are never moved: they are genuinely in flight. Unpinned requested windows that `resident`
	// says still own blocks are returned so the caller can unbind them before repacking. A scattered pinned
	// range therefore becomes movable only after its submission pin has retired.
	[[nodiscard]] bool PlanReclaim(uint64_t relative, uint64_t size, std::vector<uint32_t>* windows,
	                               const Resident& resident = {}) const;
	void Free(uint64_t relative);
	void Pin(uint64_t relative, uint64_t size);
	// Extends the pin to at least `tick`; RetirePins() releases it once that submission is known complete.
	void PinUntil(uint64_t relative, uint64_t size, uint64_t tick);
	void RetirePins(uint64_t completed_tick);
	// Advances the submitted boundary. Pins beyond it remain pending and do not protect their windows (the GPU
	// has not seen them yet, so admission may repack them); pins at or below it become in-flight protection.
	void ReleasePendingPins(uint64_t submitted_tick);
	void Unpin(uint64_t relative);
	[[nodiscard]] uint64_t Offset(uint64_t relative) const noexcept;
	[[nodiscard]] uint64_t GuestOffset(uint64_t offset) const noexcept;
	[[nodiscard]] bool Pinned(uint64_t relative) const noexcept;
	[[nodiscard]] uint64_t PinTick(uint64_t relative) const noexcept;
	[[nodiscard]] Occupancy Counts() const;

private:
	void PinLocked(uint64_t relative, uint64_t size, uint64_t tick);
	[[nodiscard]] bool Place(uint32_t first, uint32_t count, uint64_t low, uint64_t size);
	[[nodiscard]] bool Relocate(uint32_t first, uint32_t count, uint64_t low, uint64_t size, std::vector<Move>* moves,
	                            std::vector<uint32_t>* dropped, const Droppable& droppable);

	uint64_t m_span;
	uint64_t m_capacity;
	std::vector<uint32_t> m_windows;
	std::vector<uint32_t> m_guest_windows;
	std::vector<uint8_t> m_pinned;
	std::vector<uint64_t> m_pin_tick;
	std::vector<uint64_t> m_pin_protected;
	std::map<uint64_t, std::vector<uint32_t>> m_pin_records;
	uint64_t m_submitted_tick = 0;
	mutable std::mutex m_mutex;
};

}
