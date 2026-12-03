#include "graphics/host_gpu/guestMappingSpace.h"
#include "graphics/host_gpu/renderer/cache/mirrorWindowTable.h"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#include "prx/libkernel/include/Api.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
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
	Check(both.Map(2 * Window, 1, true) && both.Map(5 * Window, 1, true) && both.Map(6 * Window + 4, 1, true),
	      "both windows used by the GPU, the home slot of the upper one held by another window used by the GPU");
	Check(!both.Map(6 * Window - 8, 16) && both.Offset(5 * Window) == Window && both.Offset(6 * Window) == 0,
	      "two used windows on non-adjacent slots keep their slots");
	both.Free(6 * Window);
	both.Free(2 * Window);
	Check(!both.Pinned(6 * Window) && both.Map(6 * Window - 8, 16) && both.Offset(6 * Window) == both.Offset(5 * Window) + Window,
	      "a released window is placed again next to its neighbour");

	MirrorWindowTable idle(8 * Window, 4 * Window);
	Check(idle.Map(2 * Window, 1) && idle.Map(5 * Window, 1, true) && idle.Map(6 * Window + 4, 1, true),
	      "the home slot of the upper used window held by a window without GPU use");
	Check(idle.Offset(6 * Window) == 2 * Window && idle.Offset(2 * Window) != UINT64_MAX && idle.Offset(2 * Window) != 2 * Window &&
	          idle.GuestOffset(idle.Offset(2 * Window)) == 2 * Window && !idle.Pinned(2 * Window),
	      "the window used by the GPU takes its home slot and the idle holder keeps another slot");
	Check(idle.Map(6 * Window - 8, 16, true) && idle.Offset(6 * Window + 7) - idle.Offset(6 * Window - 8) == 15,
	      "the range across both used windows is mapped without moving them");
}

constexpr uint64_t SessionMirror = uint64_t{768} << 30;
constexpr uint64_t SessionSlots = SessionMirror / Window;

void Squat(MirrorWindowTable& table) {
	constexpr uint64_t Chain = 0xc680 - 0x5082, Top = 0xc685, Hole = 0xd4;
	Check(table.Map(Chain * Window, (Top - Chain) * Window) && table.Offset(Chain * Window) == 0,
	      "a guest run that would pass the end of the mirror from its home slot is placed from slot 0");
	for (uint64_t window = Chain + Hole; window < 0xc680; ++window) table.Free(window * Window);
	for (uint64_t window = 0xc680; window < Top; ++window) {
		Check(table.Offset(window * Window) == (window - Chain) * Window && !table.Pinned(window * Window),
		      "windows 0xc680-0xc684 without GPU use hold the home slots of 0x5082-0x5086");
	}
	Check(table.Offset((Chain + Hole - 1) * Window) == (Hole - 1) * Window && table.GuestOffset(Hole * Window) == UINT64_MAX,
	      "the lowest free slot is 0xd4, as in the three sessions");
}

void Use(MirrorWindowTable& table, uint64_t window, bool admitted) {
	Check(!admitted || table.Map(window * Window, Window), "the guest maps the window");
	Check(table.Map(window * Window + 0x1000, 0x1000, true) && table.Pinned(window * Window), "the GPU requests a range inside the window");
	Check(table.Offset(window * Window) == window % SessionSlots * Window, "a window with GPU work sits on its home slot");
}

void Spanned(MirrorWindowTable& table, uint64_t address, uint64_t bytes, const char* session) {
	Check(table.Map(address, bytes, true), session);
	Check(table.Offset(address + bytes - 1) - table.Offset(address) == bytes - 1, "the logged range is contiguous in the mirror");
	for (uint64_t window = address / Window; window <= (address + bytes - 1) / Window; ++window) {
		Check(table.Pinned(window * Window) && table.GuestOffset(table.Offset(window * Window)) == window * Window,
		      "every window of the logged range is pinned and found back");
	}
	for (uint64_t window = 0xc680; window < 0xc685; ++window) {
		Check(table.GuestOffset(table.Offset(window * Window)) == window * Window && !table.Pinned(window * Window),
		      "the idle windows that held the home slots keep a slot");
	}
}

void CheckLoggedSessions() {
	static_assert(SessionSlots == 0xc000);
	for (const bool admitted: {false, true}) {
		MirrorWindowTable dispcpu(End, SessionMirror);
		Squat(dispcpu);
		Use(dispcpu, 0x5085, admitted);
		Use(dispcpu, 0x5084, admitted);
		Spanned(dispcpu, 0x508455e740, 0xea2dc0, "dispcpu-1: 0x5085 then 0x5084 placed and used, then the range across both");

		MirrorWindowTable heapdiag(End, SessionMirror);
		Squat(heapdiag);
		Use(heapdiag, 0x5085, admitted);
		Use(heapdiag, 0x5086, admitted);
		Use(heapdiag, 0x5084, admitted);
		Spanned(heapdiag, 0x5084d1df80, 0x806380, "heapdiag-3: 0x5085, 0x5086 then 0x5084 used, then the range across 0x5084-0x5085");

		MirrorWindowTable clock(End, SessionMirror);
		Squat(clock);
		constexpr uint64_t Other = SessionSlots + 0x10;
		Check(clock.Map(Other * Window, 1, true) && clock.Offset(Other * Window) == 0x10 * Window,
		      "another window with GPU work takes its home slot from an idle holder");
		Use(clock, 0x5084, admitted);
		Use(clock, 0x5085, admitted);
		Spanned(clock, 0x5083cb1e40, 0x1363cc0, "clock-1: 0x5084 and 0x5085 used, then the range across 0x5083-0x5085");
	}
}

void CheckAliasFreeBand() {
	constexpr unsigned slots = 32, band = 24, guests = 3 * slots;
	MirrorWindowTable table(guests * Window, slots * Window);
	std::mt19937 random(613);
	unsigned requests = 0, evictions = 0;
	const auto free_slots = [&] {
		unsigned count = 0;
		for (unsigned s = 0; s < slots; ++s) count += table.GuestOffset(s * Window) == UINT64_MAX;
		return count;
	};
	for (unsigned iteration = 0; iteration < 60000; ++iteration) {
		while (free_slots() < 8) {
			const unsigned g = random() % guests;
			if (!table.Pinned(g * Window)) table.Free(g * Window);
		}
		const auto kind = random() % 8;
		if (kind < 2) {
			const unsigned g = random() % guests;
			if (g < slots || g >= slots + band || random() % 4 == 0) table.Free(g * Window);
			continue;
		}
		if (kind < 5) {
			const unsigned g = random() % (guests - 2);
			if (free_slots() >= 12) (void)table.Map(g * Window + random() % Window, Window + random() % Window);
			continue;
		}
		const unsigned count = 1 + random() % 4;
		const unsigned g = slots + random() % (band - count + 1);
		const uint64_t start = g * Window + random() % Window;
		const uint64_t finish = count == 1 ? start + 1 + random() % ((g + 1) * Window - start) : (g + count - 1) * Window + 1 + random() % Window;
		unsigned idle_on_homes = 0;
		for (unsigned n = 0; n < count; ++n) {
			const auto holder = table.GuestOffset((g + n - slots) * Window);
			idle_on_homes += holder != UINT64_MAX && holder / Window != g + n;
		}
		Check(table.Map(start, finish - start, true), "a pinned range in a band without aliases is always mapped");
		Check(table.Offset(finish - 1) - table.Offset(start) == finish - start - 1, "the pinned range is contiguous");
		++requests;
		evictions += idle_on_homes;
		for (unsigned w = slots; w < slots + band; ++w) {
			if (table.Pinned(w * Window)) Check(table.Offset(w * Window) == (w - slots) * Window, "every window with GPU work in the band sits on its home slot");
		}
	}
	Check(requests != 0 && evictions != 0, "the band requests ran and moved idle holders");
}

void CheckResidualRefusals() {
	MirrorWindowTable alias(12 * Window, 4 * Window);
	Check(alias.Map(2 * Window, 1, true) && alias.Map(5 * Window, 1, true) && alias.Map(6 * Window, 1, true), "window 6 aliases window 2");
	Check(alias.Offset(6 * Window) == 0, "the alias with GPU work is placed off its home slot");
	Check(!alias.Map(6 * Window - 8, 16, true), "a range across the alias and its used neighbour is refused");
	auto refusal = alias.Explain(6 * Window - 8, 16);
	Check(refusal.window == 5 && refusal.slot == 1 && refusal.other == 6 && refusal.other_slot == 0, "the refusal names both used windows");

	MirrorWindowTable holder(12 * Window, 4 * Window);
	Check(holder.Map(2 * Window, 1, true) && holder.Map(5 * Window, 1, true), "window 2 used on the home slot of window 6");
	Check(!holder.Map(6 * Window - 8, 16, true), "a range from window 5 into window 6 is refused");
	refusal = holder.Explain(6 * Window - 8, 16);
	Check(refusal.window == 6 && refusal.slot == 2 && refusal.other == 2 && refusal.other_slot == 2, "the refusal names the used holder");

	MirrorWindowTable seam(8 * Window, 4 * Window);
	Check(seam.Map(3 * Window, 1, true) && !seam.Map(4 * Window - 8, 16, true), "a range from the last slot across the seam is refused");
	refusal = seam.Explain(4 * Window - 8, 16);
	Check(refusal.window == 3 && refusal.slot == 3 && refusal.other == UINT32_MAX, "the refusal names the window at the seam");
	Check(seam.Explain(Window, 1).window == UINT32_MAX, "a mappable range has no refusal");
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

int main() {
	CheckApertures();
	CheckUnmap();
	CheckStraddle();
	CheckRefusedRange();
	CheckLoggedSessions();
	CheckAliasFreeBand();
	CheckResidualRefusals();
	CheckWindows();
	CheckSequences();
	CheckKernelAdmission();
	std::printf("mirror admission: %u checks passed\n", checks);
}
