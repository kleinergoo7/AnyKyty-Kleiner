#include "graphics/host_gpu/renderer/cache/mirrorEviction.h"
#include "graphics/host_gpu/renderer/cache/usageBitmap.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

using Libs::Graphics::MirrorEviction;
using Libs::Graphics::UsageBitmap;

constexpr uint64_t MiB    = uint64_t {1} << 20u;
constexpr int64_t  Ms     = 1'000'000;
constexpr int64_t  Second = 1'000 * Ms;
unsigned           checks = 0;

void Check(bool ok, const char* message) {
	++checks;
	if (ok) return;
	std::fprintf(stderr, "FAILED: %s\n", message);
	std::exit(1);
}

void CheckOver() {
	Check(MirrorEviction::Over(9434103808, 13354860544) == 0, "no eviction while the device is well below its target");
	Check(MirrorEviction::Over(12509577216, 13215727616) == 0, "no eviction while more than the margin is left below the target");
	Check(MirrorEviction::Over(13222608896, 13176406016) == 13222608896 + MirrorEviction::Margin - 13176406016,
	      "the mirror is asked for what goes past the margin below the target");
	Check(MirrorEviction::Over(UINT64_MAX / 2, 0) == 0, "no target means no eviction");
}

void CheckStamps() {
	Check(MirrorEviction::Stamp(0) == 1 && MirrorEviction::Stamp(-5) == 1, "the first stamp is above the never-used stamp");
	Check(MirrorEviction::Stamp(2500 * Ms) == 2501, "stamps count milliseconds");
	Check(MirrorEviction::Stamp(INT64_MAX) == UINT32_MAX, "stamps saturate");
	Check(MirrorEviction::OlderThan(MirrorEviction::Stamp(2 * Second)) == 0, "nothing is old in the first seconds");
	Check(MirrorEviction::OlderThan(MirrorEviction::Stamp(10 * Second)) == 7001, "old means unused for the young window");
}

void CheckFrameFloor() {
	MirrorEviction::Pacer pacer;
	UsageBitmap           used(64);
	Check(pacer.Cutoff(100'000) == 0, "nothing is old before three frames were folded");
	const auto fold = [&](int64_t ns) {
		const auto stamp = pacer.StampAt(ns);
		used.Fold(stamp);
		pacer.Fold(stamp);
	};
	fold(1 * Ms);
	used.Mark(1);
	fold(7'000 * Ms);
	used.Mark(2);
	fold(14'000 * Ms);
	fold(21'000 * Ms);
	fold(28'000 * Ms);
	used.Mark(3);
	const auto cutoff = pacer.Cutoff(pacer.StampAt(28'100 * Ms));
	Check(used.Stamp(0) < cutoff, "a bound block never used can go");
	Check(used.Stamp(1) < cutoff, "a block unused for three slow frames can go");
	Check(used.Stamp(2) >= cutoff, "a block unused for two slow frames stays although fourteen seconds have passed");
	Check(used.Pending(3), "a block used since the last frame is pending");

	MirrorEviction::Pacer fast;
	UsageBitmap           seen(64);
	for (int64_t frame = 0; frame < 300; ++frame) {
		if (frame % 2 == 0) seen.Mark(4);
		if (frame < 150) seen.Mark(5);
		const auto stamp = fast.StampAt(frame * 33 * Ms + 1);
		seen.Fold(stamp);
		fast.Fold(stamp);
	}
	const auto now = fast.Cutoff(fast.StampAt(299 * 33 * Ms + 1));
	Check(now == MirrorEviction::OlderThan(fast.StampAt(299 * 33 * Ms + 1)), "at 30 frames per second, the three seconds decide");
	Check(seen.Stamp(4) >= now, "at 30 frames per second, a block used every other frame stays");
	Check(seen.Stamp(5) < now, "at 30 frames per second, a block unused for five seconds goes");
}

void CheckCadence() {
	MirrorEviction::Pacer pacer;
	unsigned              samples = 0;
	uint64_t              usage   = 10'000 * MiB;
	const auto            sample  = [&] {
        ++samples;
        return MirrorEviction::Memory {usage, 12'000 * MiB};
	};
	const auto none = [](uint64_t, uint32_t) { return 0u; };
	const auto pass = [](unsigned) { return uint64_t {0}; };
	(void)pacer.Run(0, sample, none, pass);
	Check(samples == 1, "the first pass samples the device");
	(void)pacer.Run(500 * Ms, sample, none, pass);
	Check(samples == 1, "no second pass within a second");
	(void)pacer.Run(1'000 * Ms, sample, none, pass);
	Check(samples == 2 && !pacer.Pressured(), "one pass per second of wall time, without any frame");
	usage = 12'000 * MiB;
	(void)pacer.Run(2'000 * Ms, sample, none, pass);
	Check(pacer.Pressured(), "a device past the margin is under pressure");
	pacer.NoteFresh(MirrorEviction::RushBytes);
	(void)pacer.Run(2'050 * Ms, sample, none, pass);
	Check(samples == 3, "fresh blocks do not bring a pass sooner than the rush delay");
	(void)pacer.Run(2'100 * Ms, sample, none, pass);
	Check(samples == 4, "fresh blocks under pressure bring the next pass forward");
	pacer.NoteFresh(MirrorEviction::RushBytes - 1);
	(void)pacer.Run(2'300 * Ms, sample, none, pass);
	Check(samples == 4, "a few fresh blocks wait for the second");
}

void CheckChoose() {
	constexpr uint32_t slots = 8;
	constexpr uint64_t block = 4 * MiB;
	const std::vector<uint32_t> live {8, 6, 2, 0};
	std::vector<MirrorEviction::Candidate> candidates;
	for (uint64_t index = 0; index < 8; index++) candidates.push_back({index, 0, 10, false});
	for (uint64_t index = 8; index < 12; index++) candidates.push_back({index, 1, 1, false});
	candidates.push_back({16, 2, 20, true});
	candidates.push_back({17, 2, 20, true});
	std::vector<uint64_t> out;

	MirrorEviction::Choose(candidates, live, slots, block, 32 * MiB, out);
	Check(out.size() == 8 && out.front() == 0 && out.back() == 7, "a whole chunk goes before older blocks of a shared chunk");

	MirrorEviction::Choose(candidates, live, slots, block, 1 * MiB, out);
	Check(out.size() == 8 && out.front() == 0, "the chunk without device blocks goes first");

	MirrorEviction::Choose(candidates, live, slots, block, 64 * MiB, out);
	Check(out.size() == 10 && std::count(out.begin(), out.end(), 16) == 1,
	      "both whole chunks go when one is not enough, device blocks last");

	MirrorEviction::Choose(candidates, live, slots, block, 64 * MiB + 8 * MiB, out);
	Check(out.size() == 10, "free slots of the remaining chunks absorb what whole chunks did not give back");

	MirrorEviction::Choose(candidates, live, slots, block, 64 * MiB + 16 * MiB, out);
	Check(out.size() == 12 && std::count(out.begin(), out.end(), 8) == 1,
	      "past the free slots, blocks of a shared chunk go too");

	std::vector<MirrorEviction::Candidate> big;
	const std::vector<uint32_t>            full(200, slots);
	for (uint64_t index = 0; index < 200 * slots; index++) big.push_back({index, static_cast<uint32_t>(index / slots), 1, false});
	MirrorEviction::Choose(big, full, slots, block, 4096 * MiB, out);
	Check(out.size() * block <= MirrorEviction::MaxBytes && out.size() * block >= MirrorEviction::MaxBytes - 32 * MiB,
	      "one pass gives back at most its cap");
}

struct Device {
	static constexpr uint64_t Total     = 16'384 * MiB;
	static constexpr uint64_t Reserve   = 1'536 * MiB;
	static constexpr uint64_t Guard     = 15'872 * MiB;
	static constexpr uint64_t Headroom  = 768 * MiB;
	static constexpr uint64_t Textures  = 10'472 * MiB;
	uint64_t                  outside   = 2'317 * MiB;
};

class Mirror {
public:
	static constexpr uint32_t BlockBits = 16;
	static constexpr uint64_t Block     = uint64_t {1} << BlockBits;
	static constexpr uint32_t Slots     = static_cast<uint32_t>((32 * MiB) / Block);
	static constexpr uint64_t Blocks    = (uint64_t {64} << 30u) / Block;

	Mirror() : m_used(Blocks), m_bound((Blocks + 63) / 64, 0), m_chunk_of(Blocks, MirrorEviction::NoChunk), m_slot_of(Blocks, 0) {}

	void Bind(uint64_t block) {
		if (Bound(block)) return;
		m_bound[block / 64] |= uint64_t {1} << (block % 64);
		uint32_t chunk = 0, index = 0;
		if (m_current != MirrorEviction::NoChunk && m_next[m_current] < Slots) {
			chunk = m_current;
			index = m_next[chunk]++;
		} else if (!m_free.empty()) {
			chunk = m_free.back().first;
			index = m_free.back().second;
			m_free.pop_back();
		} else {
			chunk = static_cast<uint32_t>(m_live.size());
			for (uint32_t free = 0; free < m_live.size(); free++) {
				if (m_live[free] == 0 && !m_present[free]) {
					chunk = free;
					break;
				}
			}
			if (chunk == m_live.size()) {
				m_live.push_back(0);
				m_next.push_back(0);
				m_present.push_back(false);
			}
			m_present[chunk] = true;
			m_next[chunk]    = 1;
			m_current        = chunk;
			index            = 0;
		}
		m_live[chunk]++;
		m_chunk_of[block] = chunk;
		m_slot_of[block]  = index;
	}

	void Release(uint64_t block) {
		if (!Bound(block)) return;
		m_bound[block / 64] &= ~(uint64_t {1} << (block % 64));
		const auto chunk = m_chunk_of[block];
		m_chunk_of[block] = MirrorEviction::NoChunk;
		m_live[chunk]--;
		m_free.emplace_back(chunk, m_slot_of[block]);
		if (m_live[chunk] == 0) {
			m_present[chunk] = false;
			std::erase_if(m_free, [chunk](const auto& slot) { return slot.first == chunk; });
			if (m_current == chunk) m_current = MirrorEviction::NoChunk;
		}
	}

	void Use(uint64_t block) { m_used.Mark(block); }
	void Use(uint64_t first, uint64_t last) { m_used.Mark(first, last); }
	void Fold(uint32_t stamp) { m_used.Fold(stamp); }
	[[nodiscard]] bool Bound(uint64_t block) const { return (m_bound[block / 64] >> (block % 64) & 1u) != 0; }

	[[nodiscard]] uint64_t Bytes() const {
		uint64_t chunks = 0;
		for (const auto present: m_present) chunks += present ? 1u : 0u;
		return chunks * Slots * Block;
	}

	const std::vector<uint64_t>& Pick(uint64_t over, uint32_t older_than) {
		MirrorEviction::Collect(
		    m_bound.size(), [this](uint64_t word) { return m_bound[word]; }, [](uint64_t) { return uint64_t {0}; }, m_used,
		    older_than, [this](uint64_t block) { return m_chunk_of[block]; }, m_candidates);
		std::vector<uint32_t> live(m_live.size(), 0);
		for (size_t chunk = 0; chunk < m_live.size(); chunk++) live[chunk] = m_present[chunk] ? m_live[chunk] : 0;
		MirrorEviction::Choose(m_candidates, live, Slots, Block, over, m_chosen);
		return m_chosen;
	}

private:
	UsageBitmap                                  m_used;
	std::vector<uint64_t>                        m_bound;
	std::vector<uint32_t>                        m_chunk_of;
	std::vector<uint32_t>                        m_slot_of;
	std::vector<uint32_t>                        m_live;
	std::vector<uint32_t>                        m_next;
	std::vector<bool>                            m_present;
	std::vector<std::pair<uint32_t, uint32_t>>   m_free;
	uint32_t                                     m_current = MirrorEviction::NoChunk;
	std::vector<MirrorEviction::Candidate>       m_candidates;
	std::vector<uint64_t>                        m_chosen;
};

struct Exploration {
	uint64_t highest      = 0;
	uint64_t passes       = 0;
	uint64_t evicted      = 0;
	uint64_t reread_fresh = 0;
};

Exploration Explore(bool evict) {
	constexpr int64_t  Tick         = 250 * Ms;
	constexpr int64_t  SlowFrame    = 7'000 * Ms;
	constexpr int64_t  Length       = 150 * Second;
	constexpr uint64_t WorkingBytes = 800 * MiB;
	constexpr uint64_t OldBytes     = 1'200 * MiB;
	constexpr uint64_t FrameBytes   = 320 * MiB;
	constexpr uint64_t PerTick      = FrameBytes / Mirror::Block / (SlowFrame / Tick);

	Device                device;
	Mirror                mirror;
	MirrorEviction::Pacer pacer;
	Exploration           result;
	const uint64_t        working = WorkingBytes / Mirror::Block;
	const uint64_t        old     = OldBytes / Mirror::Block;
	for (uint64_t block = 0; block < working + old; block++) mirror.Bind(block);
	uint64_t next = working + old;

	const auto fold = [&](int64_t now) {
		const auto stamp = pacer.StampAt(now);
		mirror.Fold(stamp);
		pacer.Fold(stamp);
	};
	int64_t now = 1;
	for (int frame = 0; frame < 90; frame++, now += 33 * Ms) {
		mirror.Use(0, working - 1);
		fold(now);
	}
	const auto sample = [&] {
		const auto usage  = Device::Textures + mirror.Bytes();
		const auto avail  = Device::Total - device.outside;
		const auto target = avail - std::min(Device::Reserve, avail);
		return MirrorEviction::Memory {usage, target};
	};
	const auto pick = [&](uint64_t over, uint32_t older_than) -> const std::vector<uint64_t>& { return mirror.Pick(over, older_than); };
	const auto release = [&](const std::vector<uint64_t>& victims) -> uint64_t {
		if (!evict) return 0;
		for (const auto block: victims) mirror.Release(block);
		result.passes += victims.empty() ? 0 : 1;
		result.evicted += victims.size();
		return victims.size();
	};
	const auto start = now;
	uint64_t   frame_first = next;
	int64_t    frame_end   = start + SlowFrame;
	while (now - start < Length) {
		result.highest = std::max(result.highest, device.outside + Device::Textures + mirror.Bytes());
		if (now - start >= 60 * Second) device.outside = (2'317 + 113) * MiB;
		mirror.Use(0, working - 1);
		uint64_t fresh = 0;
		for (uint64_t index = 0; index < PerTick; index++, next++) {
			if (!mirror.Bound(next)) fresh += Mirror::Block;
			mirror.Use(next);
			mirror.Bind(next);
		}
		pacer.NoteFresh(fresh);
		for (auto block = frame_first; block < next; block++) {
			if (!mirror.Bound(block)) result.reread_fresh++;
			mirror.Use(block);
			mirror.Bind(block);
		}
		(void)pacer.Run(now, sample, pick, release);
		if (now >= frame_end) {
			fold(now);
			(void)pacer.Run(now, sample, pick, release);
			frame_first = next;
			frame_end += SlowFrame;
		}
		result.highest = std::max(result.highest, device.outside + Device::Textures + mirror.Bytes());
		now += Tick;
	}
	return result;
}

void CheckExploration() {
	const auto kept = Explore(true);
	Check(kept.highest + Device::Headroom <= Device::Guard,
	      "exploring at a few frames per second keeps the card 768 MiB below the session guard");
	Check(kept.passes != 0 && kept.evicted != 0, "the mirror gives blocks back while the title explores");
	Check(kept.reread_fresh == 0, "no block used in the current frame is given back");
	const auto unplugged = Explore(false);
	Check(unplugged.highest > Device::Guard, "without the eviction the same exploration goes past the session guard");
	std::printf("exploration: highest %llu MiB with eviction (%llu passes, %llu blocks), %llu MiB without\n",
	            static_cast<unsigned long long>(kept.highest / MiB), static_cast<unsigned long long>(kept.passes),
	            static_cast<unsigned long long>(kept.evicted), static_cast<unsigned long long>(unplugged.highest / MiB));
}

}

int main() {
	CheckOver();
	CheckStamps();
	CheckFrameFloor();
	CheckCadence();
	CheckChoose();
	CheckExploration();
	std::printf("kyty_shim_mirror_eviction: ok (%u checks)\n", checks);
	return 0;
}
