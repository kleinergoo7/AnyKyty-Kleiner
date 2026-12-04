#include "graphics/host_gpu/guestMappingSpace.h"
#include "graphics/host_gpu/renderer/cache/mirrorWindowTable.h"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#include "prx/libkernel/include/Api.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

using namespace Libs::Graphics;
constexpr uint64_t Window = MirrorWindowTable::WindowSize;
constexpr uint64_t LowEnd = uint64_t{1} << 40;
constexpr uint64_t Extended = uint64_t{8} << 40;
constexpr uint64_t End = Extended + (uint64_t{1} << 39);
unsigned checks = 0;

void Check(bool ok, const char* message) {
	++checks;
	if (ok) return;
	std::fprintf(stderr, "FAILED: %s\n", message);
	std::exit(1);
}

void CheckApertures() {
	using enum GuestMappingSpace;
	struct Case { uint64_t address, size; GuestMappingSpace expected; };
	for (const auto& c : std::array{
	     Case{0, 1, Invalid}, Case{1, 0, Invalid}, Case{1, LowEnd - 1, Gpu}, Case{LowEnd - 1, 2, Invalid},
	     Case{LowEnd, Extended - LowEnd, CpuOnly}, Case{Extended - 1, 2, Invalid}, Case{Extended, End - Extended, Gpu},
	     Case{End - 1, 1, Gpu}, Case{End - 1, 2, Invalid}, Case{End, 1, CpuOnly}, Case{UINT64_MAX - 1, 1, CpuOnly}, Case{UINT64_MAX, 1, Invalid},
	     Case{UINT64_MAX, 2, Invalid}, Case{Extended - 1, UINT64_MAX, Invalid}, Case{LowEnd - 1, End - LowEnd + 2, Invalid}}) {
		Check(ClassifyGuestMapping(c.address, c.size) == c.expected, "guest aperture classification");
	}
}

void CheckUnmap() {
	using Span = std::pair<uint64_t, uint64_t>;
	auto intersections = [](uint64_t address, uint64_t size) {
		std::vector<Span> result;
		ForEachGpuUnmap(address, size, [&](uint64_t start, uint64_t bytes) { result.emplace_back(start, bytes); });
		return result;
	};
	Check(intersections(LowEnd - 1, Extended - LowEnd + 2) == std::vector<Span>{{LowEnd - 1, 1}, {Extended, 1}},
	      "unmap reports both live GPU intersections independently");
	Check(intersections(Extended - 1, 2) == std::vector<Span>{{Extended, 1}}, "unmap clips a leading gap");
	Check(intersections(End - 1, 2) == std::vector<Span>{{End - 1, 1}}, "unmap clips a trailing gap");
	Check(intersections(LowEnd, Extended - LowEnd).empty() && intersections(UINT64_MAX, 1).empty(), "unmap ignores holes and overflow");
}

void CheckWindows() {
	MirrorWindowTable empty(8 * Window, 0);
	Check(!empty.Map(0, 1), "empty mirror");
	MirrorWindowTable moving(5 * Window + 8, 2 * Window + 4);
	Check(moving.Map(2 * Window, 4) && moving.Offset(2 * Window) == 2 * Window, "window in the truncated last slot");
	Check(moving.Map(2 * Window + 3, 2) && moving.Offset(2 * Window + 4) + 1 == moving.Offset(2 * Window + 5) &&
	          moving.Offset(2 * Window + 5) < 2 * Window, "window without GPU use leaves the truncated slot");
	MirrorWindowTable map(5 * Window + 8, 2 * Window + 4);
	Check(map.Map(2 * Window, 4, true), "exact last four bytes of the mirror");
	Check(map.Offset(2 * Window + 3) == 2 * Window + 3, "last translated byte");
	Check(!map.Map(2 * Window + 3, 2) && map.Offset(2 * Window + 4) == UINT64_MAX, "truncated physical window");
	Check(!map.Map(UINT64_MAX, 2) && !map.Map(1, UINT64_MAX) && !map.Map(0, 0), "overflow and empty requests");
	Check(map.Map(5 * Window, 8), "partial last guest window");
	auto slot = map.Offset(5 * Window);
	Check(map.GuestOffset(slot + 7) == 5 * Window + 7 && map.GuestOffset(slot + 8) == UINT64_MAX, "truncated guest window");
	Check(!map.Map(5 * Window + 7, 2), "guest end plus one");
	map.Free(UINT64_MAX);
	Check(map.Offset(5 * Window) == slot, "invalid release preserves assignment");
	map.Free(5 * Window);
	Check(map.Offset(5 * Window) == UINT64_MAX && map.GuestOffset(slot) == UINT64_MAX, "bidirectional release");
	MirrorWindowTable unused(8 * Window, 3 * Window);
	Check(unused.Map(3 * Window, 1) && unused.Map(3 * Window - 1, 2), "window without GPU use leaves slot zero for its lower neighbour");
	Check(unused.Offset(3 * Window) == unused.Offset(3 * Window - 1) + 1 && !unused.Pinned(3 * Window), "moved window stays unpinned");
	MirrorWindowTable anchored(8 * Window, 3 * Window);
	Check(anchored.Map(3 * Window, 1, true) && anchored.Pinned(3 * Window), "anchor in physical slot zero");
	Check(!anchored.Map(3 * Window - 1, 2) && anchored.Offset(3 * Window - 1) == UINT64_MAX, "anchor underflow is atomic");
	Check(anchored.Map(3 * Window, 3 * Window) && anchored.Map(4 * Window - 1, 2), "exact capacity and duplicate mapping");
	Check(!anchored.Map(0, 1) && !anchored.Map(3 * Window, 3 * Window + 1), "capacity plus one");
	anchored.Free(4 * Window);
	Check(anchored.Map(Window, 1) && !anchored.Map(3 * Window, 3 * Window), "conflicting middle window");
	Check(anchored.Offset(3 * Window) == 0 && anchored.Offset(5 * Window) == 2 * Window, "conflict preserves both anchors");
}

void CheckStraddle() {
	MirrorWindowTable table(8 * Window, 4 * Window);
	Check(table.Map(2 * Window, 1) && table.Map(5 * Window, 1) && table.Map(6 * Window + 4, 1), "three single windows");
	Check(table.Offset(5 * Window) == Window && table.Offset(6 * Window) == 0 && table.Offset(2 * Window) == 2 * Window,
	      "two neighbour windows on non-adjacent slots, the next slot of the lower one held by another window");
	Check(table.Map(6 * Window - 8, 16), "a range across two windows on non-adjacent slots is mapped");
	Check(table.Offset(6 * Window + 7) - table.Offset(6 * Window - 8) == 15, "the range is contiguous in the mirror");
	Check(table.Offset(2 * Window) == 2 * Window, "the window outside the range keeps its slot");
	for (const uint64_t window: {2, 5, 6}) {
		Check(table.GuestOffset(table.Offset(window * Window)) == window * Window, "reverse lookup after the move");
	}
	Check(table.Map(6 * Window - 8, 16) && table.Offset(6 * Window + 7) - table.Offset(6 * Window - 8) == 15, "the range maps again");

	MirrorWindowTable held(8 * Window, 4 * Window);
	Check(held.Map(2 * Window, 1) && held.Map(5 * Window, 1, true) && held.Map(6 * Window + 4, 1), "lower window used by the GPU");
	const auto lower = held.Offset(5 * Window);
	Check(held.Map(6 * Window - 8, 16, true), "a range across a used window and a window on a non-adjacent slot is mapped");
	Check(held.Offset(5 * Window) == lower && held.Offset(6 * Window) == lower + Window, "the used window keeps its slot");
	Check(held.Pinned(5 * Window) && held.Pinned(6 * Window) && !held.Pinned(2 * Window), "the range is pinned, not the occupant");
	Check(held.Offset(2 * Window) != UINT64_MAX && held.Offset(2 * Window) / Window != lower / Window + 1 &&
	          held.GuestOffset(held.Offset(2 * Window)) == 2 * Window, "the occupant of the next slot moved and kept a slot");

	MirrorWindowTable busy(8 * Window, 4 * Window);
	Check(busy.Map(2 * Window, 1, true) && busy.Map(5 * Window, 1, true) && busy.Map(6 * Window + 4, 1), "occupant used by the GPU");
	const std::array before {busy.Offset(2 * Window), busy.Offset(5 * Window), busy.Offset(6 * Window)};
	Check(!busy.Map(6 * Window - 8, 16, true), "a used occupant of the next slot of a used window is not moved");
	Check(std::array {busy.Offset(2 * Window), busy.Offset(5 * Window), busy.Offset(6 * Window)} == before && !busy.Pinned(6 * Window),
	      "the refusal changes nothing");

	MirrorWindowTable both(8 * Window, 4 * Window);
	Check(both.Map(2 * Window, 1) && both.Map(5 * Window, 1, true) && both.Map(6 * Window + 4, 1, true), "both windows used by the GPU");
	Check(!both.Map(6 * Window - 8, 16) && both.Offset(5 * Window) == Window && both.Offset(6 * Window) == 0,
	      "two used windows on non-adjacent slots keep their slots");
	both.Free(6 * Window);
	Check(!both.Pinned(6 * Window) && both.Map(6 * Window - 8, 16) && both.Offset(6 * Window) == both.Offset(5 * Window) + Window,
	      "a released window is placed again next to its neighbour");
}

void CheckFullTableDrop() {
	constexpr uint64_t Slots = 8, Guests = 16;
	const auto droppable = [](uint32_t) { return true; };
	for (int mode = 0; mode < 2; ++mode) {
		MirrorWindowTable table(Guests * Window, Slots * Window);
		for (uint64_t guest = 0; guest < Slots; ++guest) Check(table.Map(guest * Window, 1), "a single unpinned window fills its slot");
		const auto full = table.Counts();
		Check(full.slots == Slots && full.used == Slots && full.pinned == 0 && full.slots - full.used == 0,
		      "the table is full of unpinned windows");
		std::array<uint64_t, Slots> before;
		for (uint64_t guest = 0; guest < Slots; ++guest) before[guest] = table.Offset(guest * Window);
		std::vector<MirrorWindowTable::Move> moves;
		std::vector<uint32_t> dropped;
		const bool moved = table.Map(10 * Window, 3 * Window, true, &moves, &dropped, mode == 0 ? droppable : MirrorWindowTable::Droppable {});
		Check(moved == (mode == 0), "only a caller that allows dropping admits a range into a full unpinned table");
		if (mode != 0) {
			Check(dropped.empty() && moves.empty(), "a refusal without a droppable predicate changes nothing");
			for (uint64_t guest = 0; guest < Slots; ++guest) Check(table.Offset(guest * Window) == before[guest], "refused windows keep their slots");
			continue;
		}
		Check(dropped.size() == 3 && moves.empty(), "three unpinned windows are dropped, not parked");
		const auto base = table.Offset(10 * Window);
		Check(base != UINT64_MAX && table.Offset(12 * Window) == base + 2 * Window, "the new range is contiguous");
		Check(table.Pinned(10 * Window) && table.Pinned(11 * Window) && table.Pinned(12 * Window), "the new range is pinned");
		Check(table.GuestOffset(table.Offset(10 * Window)) == 10 * Window, "reverse lookup of the admitted range");
		for (const auto window: dropped) {
			Check(window < Slots && table.Offset(window * Window) == UINT64_MAX && !table.Pinned(window * Window),
			      "a dropped window loses its slot and pin");
		}
		const auto after = table.Counts();
		Check(after.used == Slots && after.pinned == 3, "the full table stays full, with the new range pinned");
	}
}

void CheckDroppableSelection() {
	constexpr uint64_t Slots = 3, Guests = 8;
	const auto refuse_one = [](uint32_t window) { return window != 1; };
	MirrorWindowTable table(Guests * Window, Slots * Window);
	for (uint64_t guest = 0; guest < Slots; ++guest) Check(table.Map(guest * Window, 1), "fill three unpinned slots");
	std::vector<uint32_t> dropped;
	Check(!table.Map(5 * Window, 2 * Window, false, nullptr, &dropped, refuse_one),
	      "a droppable predicate can keep one unpinned window from making room");
	Check(dropped.empty() && table.Offset(Window) != UINT64_MAX, "the refused window keeps its slot");
	const auto allow_all = [](uint32_t) { return true; };
	Check(table.Map(5 * Window, 2 * Window, false, nullptr, &dropped, allow_all), "the same range is admitted when dropping is allowed");
	Check(dropped.size() == 2, "two occupants are dropped for the two-window range");
}

void CheckPinnedWindowsSurviveDropping() {
	constexpr uint64_t Slots = 6, Guests = 16;
	const auto droppable = [](uint32_t) { return true; };
	MirrorWindowTable table(Guests * Window, Slots * Window);
	for (uint64_t guest = 0; guest < 4; ++guest) Check(table.Map(guest * Window, 1, true), "a pinned window fills its slot");
	for (uint64_t guest = 4; guest < Slots; ++guest) Check(table.Map(guest * Window, 1), "an unpinned window fills its slot");
	std::array<uint64_t, Slots> before;
	for (uint64_t guest = 0; guest < Slots; ++guest) before[guest] = table.Offset(guest * Window);
	std::vector<MirrorWindowTable::Move> moves;
	std::vector<uint32_t> dropped;
	Check(!table.Map(10 * Window, 4 * Window, true, &moves, &dropped, droppable), "a range that must evict pinned windows is refused");
	Check(dropped.empty() && moves.empty(), "pinned windows are never dropped or moved");
	for (uint64_t guest = 0; guest < Slots; ++guest) Check(table.Offset(guest * Window) == before[guest], "the refused windows keep their slots");
	Check(table.Offset(10 * Window) == UINT64_MAX, "the refused range has no slot");
}

void CheckPlanResidentReclaim() {
	constexpr uint64_t Slots = 8, Guests = 16;
	MirrorWindowTable table(Guests * Window, Slots * Window);
	for (uint64_t guest = 0; guest < Slots; ++guest) Check(table.Map(guest * Window, 1), "fill a slot with an unpinned window");
	// A resident window is still requested by the GPU and therefore not droppable by the old path.
	const auto resident = [](uint32_t) { return false; };
	std::vector<uint32_t> dropped;
	Check(!table.Map(10 * Window, 3 * Window, true, nullptr, &dropped, resident),
	      "resident unpinned windows are not dropped without reclamation");
	Check(dropped.empty() && table.Counts().used == Slots, "the refused range changes nothing");
	std::vector<uint32_t> victims;
	Check(table.PlanReclaim(10 * Window, 3 * Window, &victims), "a full table plans reclamation of resident windows");
	Check(victims.size() == 3, "the plan names exactly the windows of the target run");
	for (const auto window: victims) Check(table.Offset(window * Window) != UINT64_MAX, "planning does not remove a window before its unbind");
	for (const auto window: victims) table.Free(window * Window);
	Check(table.Map(10 * Window, 3 * Window, true, nullptr, &dropped, resident), "the reclaimed run admits the range");
	Check(table.Offset(12 * Window) == table.Offset(10 * Window) + 2 * Window, "the admitted range is contiguous");
	Check(table.Pinned(10 * Window) && table.Pinned(12 * Window), "the admitted range is pinned");
}

void CheckPlanFenceOrdering() {
	constexpr uint64_t Slots = 4, Guests = 8;
	MirrorWindowTable table(Guests * Window, Slots * Window);
	for (uint64_t guest = 0; guest < Slots; ++guest) Check(table.Map(guest * Window, 1), "fill four resident slots");
	std::vector<uint32_t> victims;
	Check(table.PlanReclaim(6 * Window, 2 * Window, &victims) && victims.size() == 2, "plan two victims for a two-window range");
	// The plan runs while the old sparse binds are still live: the range must stay refused and no slot may move.
	Check(!table.Map(6 * Window, 2 * Window, true), "the range is refused while the victims' unbind is unfinished");
	Check(table.Counts().used == Slots && table.Offset(6 * Window) == UINT64_MAX, "no slot is reused before the fence");
	table.Free(victims[0] * Window);
	Check(!table.Map(6 * Window, 2 * Window, true), "one completed unbind is not enough for two windows");
	table.Free(victims[1] * Window);
	Check(table.Map(6 * Window, 2 * Window, true), "the range is admitted only after both slots are free");
	Check(table.Offset(7 * Window) == table.Offset(6 * Window) + Window, "the range is contiguous after the fence");
}

void CheckTimelinePinLifetime() {
	MirrorWindowTable table(8 * Window, 4 * Window);
	Check(table.Map(2 * Window, 2 * Window, true, nullptr, nullptr, {}, 5), "pin a range for submission 5");
	Check(!table.Pinned(2 * Window) && table.PinTick(2 * Window) == 5,
	      "a pin for the still-recording tick 5 is pending, not protection");
	table.ReleasePendingPins(5);
	Check(table.Pinned(2 * Window) && table.Pinned(3 * Window) && table.PinTick(2 * Window) == 5,
	      "submitting tick 5 activates its pin");
	table.RetirePins(4);
	Check(table.Pinned(2 * Window) && table.PinTick(2 * Window) == 5, "an unfinished submission keeps its pin");
	table.RetirePins(5);
	Check(!table.Pinned(2 * Window) && !table.Pinned(3 * Window), "retiring submission 5 unpins the range");
	table.PinUntil(2 * Window, 2 * Window, 9);
	Check(!table.Pinned(2 * Window), "a later unsubmitted pin stays pending and movable");
	table.ReleasePendingPins(8);
	Check(!table.Pinned(2 * Window) && table.PinTick(2 * Window) == 9,
	      "submitted tick 8 does not activate a pin for tick 9");
	table.ReleasePendingPins(9);
	Check(table.Pinned(2 * Window) && table.Pinned(3 * Window) && table.PinTick(2 * Window) == 9,
	      "submitting tick 9 activates the extended pin");
	table.RetirePins(8);
	Check(table.Pinned(2 * Window), "the earlier retirement does not clear the tick 9 pin");
	table.RetirePins(9);
	Check(!table.Pinned(2 * Window) && !table.Pinned(3 * Window), "the latest submission retires the pin");

	MirrorWindowTable overlap(8 * Window, 4 * Window);
	Check(overlap.Map(2 * Window, 2 * Window, true, nullptr, nullptr, {}, 5), "pin a window for submission 5");
	overlap.ReleasePendingPins(5);
	overlap.PinUntil(2 * Window, 2 * Window, 9);
	Check(overlap.Pinned(2 * Window), "a later pending pin does not clear the in-flight tick 5 protection");
	overlap.ReleasePendingPins(8);
	Check(overlap.Pinned(2 * Window), "tick 9 is still pending, tick 5 still protects the window");
	overlap.RetirePins(5);
	Check(!overlap.Pinned(2 * Window), "retiring tick 5 leaves only the movable pending tick 9 pin");
	overlap.ReleasePendingPins(9);
	Check(overlap.Pinned(2 * Window), "submitting tick 9 restores protection until it retires");
	overlap.RetirePins(9);
	Check(!overlap.Pinned(2 * Window), "tick 9 retirement finishes the overlap sequence");
}

void CheckPlanPinnedProtection() {
	constexpr uint64_t Slots = 6, Guests = 16;
	MirrorWindowTable table(Guests * Window, Slots * Window);
	for (uint64_t guest = 0; guest < 4; ++guest) Check(table.Map(guest * Window, 1, true), "fill a pinned slot");
	for (uint64_t guest = 4; guest < Slots; ++guest) Check(table.Map(guest * Window, 1), "fill an unpinned slot");
	std::vector<uint32_t> victims;
	Check(!table.PlanReclaim(10 * Window, 6 * Window, &victims), "no run can reclaim a pinned window");
	Check(victims.empty(), "a refused plan names no victim");
	Check(table.PlanReclaim(10 * Window, 2 * Window, &victims) && victims.size() == 2, "a run of unpinned slots is still reclaimable");
	for (uint64_t guest = 0; guest < 4; ++guest) Check(table.Offset(guest * Window) != UINT64_MAX && table.Pinned(guest * Window),
	                                                    "pinned windows keep their slots through planning");
}

void CheckFragmentedReclaim() {
	constexpr uint64_t Slots = 64, Guests = 128;
	MirrorWindowTable table(Guests * Window, Slots * Window);
	for (uint64_t guest = 0; guest < Slots; ++guest) Check(table.Map(guest * Window, 1), "fill the fragmented table");
	for (uint64_t slot = 0; slot < Slots; slot += 3) table.Free(slot * Window);
	std::vector<uint32_t> victims;
	Check(table.PlanReclaim(100 * Window, 12 * Window, &victims), "a fragmented table plans a twelve-window run");
	Check(!victims.empty() && victims.size() <= 12, "the plan reclaims the resident windows inside one run");
	for (const auto window: victims) table.Free(window * Window);
	Check(table.Map(100 * Window, 12 * Window, true), "the fragmented table admits the twelve-window range");
	Check(table.Offset(111 * Window) == table.Offset(100 * Window) + 11 * Window, "the whole twelve-window span is contiguous");

	MirrorWindowTable pinned(Guests * Window, Slots * Window);
	for (uint64_t guest = 0; guest < Slots; ++guest) Check(pinned.Map(guest * Window, 1, guest % 6 == 0), "scatter pinned windows every six slots");
	victims.clear();
	Check(!pinned.PlanReclaim(100 * Window, 12 * Window, &victims), "pinned windows every six slots block every twelve-window run");
}

void CheckPrtReservation() {
	constexpr uint64_t Reservation = uint64_t{288} << 30;
	constexpr uint64_t Capacity = uint64_t{40} << 30;
	constexpr uint64_t Slots = Capacity / Window;
	constexpr uint64_t Segment = uint64_t{2} << 30;
	MirrorWindowTable table(Reservation, Capacity);
	Check(table.Counts().slots == Slots, "the mirror has 40 GiB of slots");
	Check(!table.Map(0, Reservation), "a 288 GiB reservation cannot be mapped as one range");
	Check(table.Counts().used == 0, "the refused reservation consumes no slots");
	Check(table.Map(0, Segment, true), "one active 2 GiB segment maps");
	Check(table.Counts().used == Segment / Window && table.Counts().used < Slots, "the segment does not consume the whole table");
	const auto far = Reservation - 12 * Window;
	Check(table.Map(far, 12 * Window, true), "a twelve-window range near the end of the reservation maps");
	Check(table.Offset(far + 11 * Window) == table.Offset(far) + 11 * Window, "the far range is contiguous");
}

void CheckScatteredPinnedRangeReclaim() {
	// Reproduces the live refusal: 2011/2560 slots used, exactly 19 pinned windows that are the
	// requested range itself, 1992 unpinned residents and 549 fragmented free slots.
	constexpr uint64_t Slots = 2560, Guests = 4096;
	constexpr uint64_t RangeFirst = 3000, RangeCount = 19;
	constexpr uint64_t HomeFirst = RangeFirst % Slots;
	constexpr uint64_t Freed = 568;
	MirrorWindowTable table(Guests * Window, Slots * Window);
	for (uint64_t guest = 0; guest < Slots; ++guest) Check(table.Map(guest * Window, 1), "fill the live-size mirror");
	uint64_t freed = 0;
	for (uint64_t slot = 0; slot < Slots && freed < Freed; ++slot) {
		// Keep the range's home slots occupied so each pinned window is placed in a different free hole.
		if (slot >= HomeFirst && slot < HomeFirst + RangeCount) continue;
		if (slot % 4 != 0) continue;
		table.Free(slot * Window);
		++freed;
	}
	Check(freed == Freed, "fragment 568 slots of the 2560-slot table");
	for (uint64_t n = 0; n < RangeCount; ++n) {
		Check(table.Map((RangeFirst + n) * Window, Window, true, nullptr, nullptr, {}, 7),
		      "pin one window of the requested range in a hole for submission 7");
	}
	const auto before = table.Counts();
	Check(before.slots == Slots && before.used == 2011 && before.pinned == 0 &&
	          before.slots - before.used == 549,
	      "the live occupancy is reproduced with the pins still pending");
	std::vector<uint32_t> victims;
	Check(table.PinTick(RangeFirst * Window) == 7, "the scattered range is pinned for the unsubmitted tick 7");
	Check(table.PlanReclaim(RangeFirst * Window, RangeCount * Window, &victims),
	      "a scattered range pinned only for the current tick can be repacked");
	table.ReleasePendingPins(7);
	Check(table.Counts().pinned == RangeCount &&
	          !table.PlanReclaim(RangeFirst * Window, RangeCount * Window, &victims),
	      "once tick 7 is submitted its pins block the repack");
	table.RetirePins(7);
	Check(table.Counts().pinned == 0, "retiring tick 7 unpins the scattered range");
	Check(table.PlanReclaim(RangeFirst * Window, RangeCount * Window, &victims),
	      "the retired scattered range now has a reclaim plan");
	for (const auto window: victims) table.Free(window * Window);
	Check(table.Map(RangeFirst * Window, RangeCount * Window, true, nullptr, nullptr, {}, 8),
	      "the repacked range is admitted for the next submission");
	table.ReleasePendingPins(8);
	Check(table.Offset((RangeFirst + RangeCount - 1) * Window) ==
	          table.Offset(RangeFirst * Window) + (RangeCount - 1) * Window,
	      "the full nineteen-window span is contiguous");
	Check(table.Pinned(RangeFirst * Window) && table.Pinned((RangeFirst + RangeCount - 1) * Window),
	      "the repacked range is pinned again");
}

void CheckSharedBoundaryStability() {
	// Two non-overlapping guest ranges that share one 16 MiB window at their boundary:
	//   A = windows 4112..4122 (0x1010000000..), B = windows 4105..4112 (..0x1010000000).
	// This is the live run-modern shape: the shared window was dragged between slot 0x769 and
	// 0x7da on every alternating request. Placement must keep the shared pinned window put.
	constexpr uint64_t Slots = 2560, Guests = 8192;
	constexpr uint64_t Shared = 4112;
	constexpr uint64_t AFirst = 4112, ACount = 11;
	constexpr uint64_t BFirst = 4105, BCount = 8;
	struct Placement {
		uint64_t guest;
		uint64_t slot;
		bool     pin;
	};
	const std::array placements {
	    Placement {4119, 0x617, false}, Placement {4120, 0x618, false}, Placement {4121, 0x619, false},
	    Placement {4122, 0x61a, false}, Placement {4105, 0x762, false}, Placement {4106, 0x763, false},
	    Placement {4107, 0x764, false}, Placement {4108, 0x765, false}, Placement {4109, 0x766, false},
	    Placement {4110, 0x767, false}, Placement {4111, 0x768, false}, Placement {4112, 0x769, true},
	    Placement {4113, 0x76a, false}, Placement {4114, 0x76b, false}, Placement {4115, 0x76c, false},
	    Placement {4116, 0x76d, false}, Placement {4117, 0x76e, false}, Placement {4118, 0x76f, false}};
	MirrorWindowTable table(Guests * Window, Slots * Window);
	for (uint64_t guest = 0; guest < Slots; ++guest) Check(table.Map(guest * Window, 1), "fill the shared-boundary table");
	for (const auto& placement: placements) table.Free(placement.slot * Window);
	for (const auto& placement: placements) {
		Check(table.Map(placement.guest * Window, Window, placement.pin, nullptr, nullptr, {}, placement.pin ? 1 : 0),
		      "place a range window in its live slot");
	}
	table.ReleasePendingPins(1);
	Check(table.Pinned(Shared * Window), "the shared boundary window is pinned");
	unsigned reclaims = 0;
	const auto admit = [&](uint64_t first, uint64_t count, uint64_t tick) {
		table.ReleasePendingPins(tick - 1);
		if (table.Map(first * Window, count * Window, true, nullptr, nullptr, {}, tick)) return true;
		for (unsigned iteration = 0; iteration < 8; ++iteration) {
			std::vector<uint32_t> victims;
			if (!table.PlanReclaim(first * Window, count * Window, &victims)) return false;
			++reclaims;
			for (const auto window: victims) table.Free(window * Window);
			if (table.Map(first * Window, count * Window, true, nullptr, nullptr, {}, tick)) return true;
		}
		return false;
	};
	Check(admit(AFirst, ACount, 1), "the split range A is admitted");
	Check(admit(BFirst, BCount, 2), "the shared-boundary range B is admitted");
	const auto warmup = reclaims;
	Check(warmup <= 2, "the warm-up needs at most one repack per range");
	uint64_t tick = 3;
	for (unsigned iteration = 0; iteration < 200; ++iteration) {
		Check(admit(AFirst, ACount, tick++), "A stays admissible across submissions");
		Check(admit(BFirst, BCount, tick++), "B stays admissible across submissions");
	}
	Check(reclaims == warmup, "alternating A and B never repacks the shared window again");
	Check(table.Offset((AFirst + ACount - 1) * Window) == table.Offset(AFirst * Window) + (ACount - 1) * Window,
	      "A stays contiguous across repeated requests");
	Check(table.Offset((BFirst + BCount - 1) * Window) == table.Offset(BFirst * Window) + (BCount - 1) * Window,
	      "B stays contiguous across repeated requests");
	Check(table.Offset(AFirst * Window) == table.Offset((BFirst + BCount - 1) * Window),
	      "A and B share the same boundary window at a stable slot");
}

void CheckPinAndUnpin() {
	MirrorWindowTable table(8 * Window, 3 * Window);
	Check(table.Map(3 * Window, 1, true) && table.Pinned(3 * Window), "a mapped window can be pinned");
	table.Pin(3 * Window, Window);
	Check(table.Pinned(3 * Window), "pinning an already pinned window is idempotent");
	table.Unpin(3 * Window);
	Check(!table.Pinned(3 * Window), "unpinning releases the window");
	Check(table.Map(3 * Window - 1, 2), "an unpinned window can move next to a new range");
	Check(table.Offset(3 * Window) == table.Offset(3 * Window - 1) + 1, "the moved window stays contiguous");
	table.Pin(4 * Window, Window);
	Check(!table.Pinned(4 * Window), "pinning an unmapped window does not invent a pin");
}

void CheckRefusedRange() {
	constexpr uint64_t Mirror = uint64_t{768} << 30;
	constexpr uint64_t Slots = Mirror / Window;
	constexpr uint64_t Address = 0x5084ea2c00, Bytes = 0x2c6500;
	constexpr uint64_t Lower = Address / Window, Upper = Lower + 1, Occupant = Lower + Slots;
	static_assert(Upper == (Address + Bytes - 1) / Window && Occupant % Slots == Lower);
	for (const bool used: {false, true}) {
		MirrorWindowTable table(End, Mirror);
		Check(table.Map(Upper * Window, 1, used) && table.Offset(Upper * Window) == Upper * Window, "upper window on its home slot");
		Check(table.Map(Occupant * Window, 1) && table.Offset(Occupant * Window) == Lower * Window, "another window on the home slot of the lower one");
		Check(table.Map(Lower * Window, 1) && table.Offset(Lower * Window) == 0, "lower window pushed to the first free slot");
		Check(table.Map(Address, Bytes, true), "the range refused in the session is mapped");
		Check(table.Offset(Address + Bytes - 1) - table.Offset(Address) == Bytes - 1, "the refused range is contiguous");
		Check(!used || table.Offset(Upper * Window) == Upper * Window, "the upper window used by the GPU keeps its slot");
		Check(table.GuestOffset(table.Offset(Occupant * Window)) == Occupant * Window, "the other window keeps a slot");
	}
}

void CheckSequences() {
	constexpr unsigned guests = 9, slots = 4;
	constexpr uint64_t capacity = (slots - 1) * Window + Window / 2;
	constexpr uint64_t none = UINT64_MAX;
	MirrorWindowTable table(guests * Window, capacity);
	std::mt19937 random(153);
	unsigned moved = 0, refused = 0, evicted = 0;
	for (unsigned iteration = 0; iteration < 40000; ++iteration) {
		const unsigned first = random() % guests;
		if (random() % 4 == 0) {
			table.Free(first * Window);
			Check(table.Offset(first * Window) == none && !table.Pinned(first * Window), "release removes the guest window and its pin");
			continue;
		}
		const bool pin = random() % 3 == 0;
		const unsigned count = 1 + random() % (guests - first);
		const uint64_t start = first * Window + random() % Window;
		const uint64_t finish = count == 1 ? start + 1 : (first + count - 1) * Window + 1 + random() % Window;
		std::array<uint64_t, guests> before;
		std::array<bool, guests> pinned;
		std::array<uint64_t, slots> holder;
		for (unsigned g = 0; g < guests; ++g) {
			before[g] = table.Offset(g * Window);
			pinned[g] = table.Pinned(g * Window);
			Check(!pinned[g] || before[g] != none, "a pinned window has a slot");
		}
		unsigned free_slots = 0;
		for (unsigned s = 0; s < slots; ++s) {
			const auto guest = table.GuestOffset(s * Window);
			holder[s] = guest == none ? none : guest / Window;
			free_slots += guest == none;
		}
		const auto inside = [&](uint64_t g) { return g >= first && g < first + count; };
		bool possible = true;
		uint64_t anchor = none;
		for (unsigned n = 0; n < count; ++n) {
			if (!pinned[first + n]) continue;
			const auto slot = before[first + n] / Window;
			if (slot < n || (anchor != none && anchor != slot - n)) possible = false;
			anchor = slot - n;
		}
		bool feasible = false;
		for (unsigned s = 0; possible && s + count <= slots; ++s) {
			if (anchor != none && s != anchor) continue;
			bool fits = s * Window + (start - first * Window) + (finish - start) <= capacity;
			unsigned available = free_slots, evictees = 0;
			for (unsigned n = 0; n < count; ++n) {
				const auto owner = holder[s + n];
				if (owner == none) {
					--available;
				} else if (!inside(owner)) {
					fits &= !pinned[owner];
					++evictees;
				}
			}
			for (unsigned n = 0; n < count; ++n) {
				const auto slot = before[first + n] / Window;
				if (before[first + n] != none && (slot < s || slot >= s + count)) ++available;
			}
			feasible |= fits && evictees <= available;
		}
		const bool accepted = table.Map(start, finish - start, pin);
		Check(accepted == feasible, "admission agrees with exhaustive placements that move only windows without GPU use");
		const auto base = accepted ? table.Offset(first * Window) / Window : none;
		unsigned placed_before = 0, placed_after = 0;
		for (unsigned g = 0; g < guests; ++g) {
			const auto offset = table.Offset(g * Window);
			placed_before += before[g] != none;
			placed_after += offset != none;
			if (pinned[g]) Check(offset == before[g] && table.Pinned(g * Window), "a window with GPU use never moves");
			if (!accepted) Check(offset == before[g] && table.Pinned(g * Window) == pinned[g], "a refusal changes nothing");
			if (accepted && !inside(g)) {
				Check(table.Pinned(g * Window) == pinned[g], "a window outside the range keeps its pin");
				if (offset != before[g]) {
					Check(before[g] / Window - base < count && offset != none && !pinned[g], "only an unpinned occupant of the range's slots moves");
					++evicted;
				}
			}
			if (accepted && inside(g)) {
				Check(offset / Window == base + (g - first), "every window of the range is on its slot");
				Check(!pin || table.Pinned(g * Window), "a pinned range pins its windows");
				moved += before[g] != none && before[g] != offset;
			}
			if (offset != none) Check(table.GuestOffset(offset) == g * Window, "reverse lookup after a sequence");
		}
		refused += !accepted;
		if (accepted) {
			Check(table.Offset(finish - 1) - table.Offset(start) == finish - start - 1, "whole admitted span is contiguous");
			unsigned fresh = 0;
			for (unsigned n = 0; n < count; ++n) fresh += before[first + n] == none;
			Check(placed_after == placed_before + fresh, "no window loses its slot");
		}
	}
	Check(moved != 0 && evicted != 0 && refused != 0, "the sequences move range windows, move occupants and refuse");
}

MirrorWindowTable syscall_windows(End, Window);

bool Admit(uintptr_t address, size_t bytes) {
	return AdmitGuestMapping(address, bytes, [](uint64_t start, uint64_t size) { return syscall_windows.Map(start, size); });
}

uintptr_t cancelled_address = 0;
size_t cancelled_bytes = 0;

void Cancel(uintptr_t address, size_t bytes) {
	cancelled_address = address;
	cancelled_bytes = bytes;
	syscall_windows.Free(address);
}

void CheckKernelAdmission() {
	DirectMemorySetMapCancellation_nid_no_patch(Cancel);
	DirectMemorySetMapAdmission_nid_no_patch(Admit);
	constexpr auto invalid_placement = (uint64_t{960} << 30) + 1;
	auto misaligned = reinterpret_cast<void*>(invalid_placement);
	bool rejected = false;
	try {
		sceKernelMapFlexibleMemory(&misaligned, PS5_PAGE_SIZE, 3, 0x10);
	} catch (const std::invalid_argument&) {
		rejected = true;
	}
	Check(rejected && cancelled_address == invalid_placement && cancelled_bytes == PS5_PAGE_SIZE, "failed host placement cancels its admission");
	Check(syscall_windows.Offset(invalid_placement) == UINT64_MAX, "cancelled guest window returns to the free pool");
	auto crossing = reinterpret_cast<void*>(LowEnd - PS5_PAGE_SIZE);
	Check(sceKernelMapFlexibleMemory(&crossing, 2 * PS5_PAGE_SIZE, 3, 0x10) == SCE_KERNEL_ERROR_ENOMEM,
	      "kernel refuses a mixed GPU and CPU range before host placement");
	auto first = reinterpret_cast<void*>((uint64_t{960} << 30) - PS5_PAGE_SIZE);
	const auto mapped = first;
	Check(sceKernelMapFlexibleMemory(&first, PS5_PAGE_SIZE, 3, 0x90) == 0 && first == mapped, "kernel maps last page of a window");
	auto* data = static_cast<volatile uint32_t*>(first);
	*data = 0x12345678;
	Check(sceKernelMapFlexibleMemory(&first, 2 * PS5_PAGE_SIZE, 3, 0x10) == SCE_KERNEL_ERROR_ENOMEM,
	      "fixed replacement across the full window is refused");
	Check(first == mapped && *data == 0x12345678, "refusal preserves original mapping and contents");
	int64_t physical = -1;
	Check(sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), 2 * PS5_PAGE_SIZE, 0, 0, &physical) == 0,
	      "allocate direct memory for a fixed replacement");
	Check(sceKernelMapDirectMemory(&first, 2 * PS5_PAGE_SIZE, 3, 0x10, physical, 0) == SCE_KERNEL_ERROR_ENOMEM,
	      "direct fixed replacement propagates capacity refusal");
	Check(first == mapped && *data == 0x12345678, "direct refusal preserves existing flexible memory");
	Check(sceKernelReleaseDirectMemory(physical, 2 * PS5_PAGE_SIZE) == 0, "release direct memory fixture");
	auto other = reinterpret_cast<void*>(Extended);
	Check(sceKernelMapFlexibleMemory(&other, PS5_PAGE_SIZE, 3, 0x90) == SCE_KERNEL_ERROR_ENOMEM, "kernel propagates capacity refusal");
	Check(sceKernelMunmap(reinterpret_cast<uint64_t>(first), PS5_PAGE_SIZE) == 0, "kernel releases fixture");
	DirectMemorySetMapAdmission_nid_no_patch(nullptr);
	DirectMemorySetMapCancellation_nid_no_patch(nullptr);
}

}

int main(int argc, char** argv) {
	// "table" runs only the pure mirror-table checks; the kernel-admission fixture needs the emulator's
	// flexible-memory host placement, which is unavailable in a plain CPU-only test environment.
	const bool table_only = argc > 1 && std::strcmp(argv[1], "table") == 0;
	CheckApertures();
	CheckUnmap();
	CheckStraddle();
	CheckRefusedRange();
	CheckWindows();
	CheckFullTableDrop();
	CheckDroppableSelection();
	CheckPinnedWindowsSurviveDropping();
	CheckPlanResidentReclaim();
	CheckPlanFenceOrdering();
	CheckTimelinePinLifetime();
	CheckPlanPinnedProtection();
	CheckFragmentedReclaim();
	CheckScatteredPinnedRangeReclaim();
	CheckSharedBoundaryStability();
	CheckPrtReservation();
	CheckPinAndUnpin();
	CheckSequences();
	if (!table_only) CheckKernelAdmission();
	std::printf("mirror admission: %u checks passed\n", checks);
}
