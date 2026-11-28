#include "graphics/host_gpu/renderer/cache/mirrorEviction.h"
#include "graphics/host_gpu/renderer/cache/usageBitmap.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

using Libs::Graphics::MirrorEviction;
using Libs::Graphics::UsageBitmap;

constexpr uint64_t MiB = uint64_t {1} << 20u;
constexpr int64_t  Ms  = 1'000'000;
unsigned           checks = 0;

void Check(bool ok, const char* message) {
	++checks;
	if (ok) return;
	std::fprintf(stderr, "FAILED: %s\n", message);
	std::exit(1);
}

struct Sample {
	uint64_t seconds;
	uint64_t usage;
	uint64_t target;
};

void CheckSessionSamples() {
	constexpr Sample samples[] {
	    {380, 9434103808, 13354860544},
	    {480, 12509577216, 13215727616},
	    {500, 13222608896, 13176406016},
	    {582, 13585416192, 13131907072},
	    {622, 13927251968, 13131972608},
	    {650, 14269087744, 13186236416},
	};
	Check(MirrorEviction::Wanted(samples[0].usage, samples[0].target) == 0, "no eviction while the device is well below its target");
	Check(MirrorEviction::Wanted(samples[1].usage, samples[1].target) == 0,
	      "no eviction while more than the margin is left below the target");
	Check(MirrorEviction::Wanted(samples[2].usage, samples[2].target) ==
	          samples[2].usage + MirrorEviction::Margin - samples[2].target,
	      "the mirror gives back what goes past the margin below the target");
	for (const auto& sample: samples) {
		if (sample.usage + MirrorEviction::Margin <= sample.target) continue;
		Check(MirrorEviction::Wanted(sample.usage, sample.target) != 0, "every sample over the target asks the mirror for blocks");
	}
	Check(MirrorEviction::Wanted(samples[5].usage, samples[5].target) == MirrorEviction::MaxBytes,
	      "one pass gives back at most its cap");
	Check(MirrorEviction::MaxBytes * (1'000'000'000 / MirrorEviction::CheckNs) >= 320 * MiB,
	      "the mirror gives back faster than the 320 MiB it bound in two seconds of the session");
	Check(MirrorEviction::Wanted(UINT64_MAX / 2, 0) == 0, "no target means no eviction");
	Check(MirrorEviction::Wanted(MirrorEviction::Margin, MirrorEviction::Margin) == MirrorEviction::Margin,
	      "a device at its target gives back the margin");
}

void CheckStamps() {
	Check(MirrorEviction::Stamp(0) == 1 && MirrorEviction::Stamp(-5) == 1, "the first stamp is above the never-used stamp");
	Check(MirrorEviction::Stamp(2500 * Ms) == 2501, "stamps count milliseconds");
	Check(MirrorEviction::Stamp(INT64_MAX) == UINT32_MAX, "stamps saturate");
	Check(MirrorEviction::OlderThan(MirrorEviction::Stamp(2 * 1000 * Ms)) == 0, "nothing is old in the first seconds");
	Check(MirrorEviction::OlderThan(MirrorEviction::Stamp(10 * 1000 * Ms)) == 7001, "old means unused for the young window");
}

void CheckSlowFrames() {
	UsageBitmap used(64);
	const auto  at = [](int64_t ms) { return MirrorEviction::Stamp(ms * Ms); };
	used.Mark(1);
	used.Fold(at(0));
	used.Mark(2);
	used.Fold(at(7'100));
	used.Mark(3);
	const auto older = MirrorEviction::OlderThan(at(14'200));
	Check(used.Stamp(1) < older && used.Stamp(2) < older,
	      "at 0.14 frames per second, blocks unused for one slow frame can go");
	Check(used.Pending(3), "a block used since the last pass is still pending and does not go");
	Check(used.Stamp(0) < older, "a bound block never used can go");

	UsageBitmap fast(64);
	for (int64_t frame = 0; frame < 300; ++frame) {
		if (frame % 2 == 0) fast.Mark(4);
		if (frame < 150) fast.Mark(5);
		fast.Fold(at(frame * 33));
	}
	const auto now = MirrorEviction::OlderThan(at(299 * 33));
	Check(fast.Stamp(4) >= now, "at 30 frames per second, a block used every other frame stays");
	Check(fast.Stamp(5) < now, "at 30 frames per second, a block unused for five seconds goes");
}

}

int main() {
	CheckSessionSamples();
	CheckStamps();
	CheckSlowFrames();
	std::printf("kyty_shim_mirror_eviction: ok (%u checks)\n", checks);
	return 0;
}
