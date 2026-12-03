#include "graphics/host_gpu/renderer/hangCapture.h"

#include <cstdio>
#include <vector>

namespace {

namespace Capture = Libs::Graphics::HangCapture;

int g_failures = 0;

void Check(bool condition, const char* what) {
	if (condition) return;
	std::fprintf(stderr, "kyty_shim_hang_capture: FAILED %s\n", what);
	g_failures++;
}

}

int main() {
	const auto plain = Capture::Parse("a1b2c3d4e5f60718,0x0f1e2d3c4b5a6978");
	Check(plain.has_value(), "two hashes parse");
	Check(plain && plain->programs == std::vector<uint64_t> {0xa1b2c3d4e5f60718ull, 0x0f1e2d3c4b5a6978ull},
	      "the hashes are read in hexadecimal, with or without 0x");
	Check(plain && plain->every == 2 && plain->frames == 40, "the default plan copies one frame in two for 40 frames");
	const auto planned = Capture::Parse("a1b2c3d4e5f60718@3x5");
	Check(planned && planned->every == 3 && planned->frames == 5, "a plan after @ sets the period and the frame count");
	Check(!Capture::Parse(""), "an empty value is refused");
	Check(!Capture::Parse("a1b2,"), "a trailing comma is refused");
	Check(!Capture::Parse("0"), "a zero hash is refused");
	Check(!Capture::Parse("a1b2@0x4"), "a zero period is refused");
	Check(!Capture::Parse("a1b2@2"), "a plan without a frame count is refused");
	Check(!Capture::Parse("a1b2@2x"), "an empty frame count is refused");
	Check(!Capture::Parse("xyz"), "a hash that is not hexadecimal is refused");

	Capture::Plan plan;
	plan.every  = 2;
	plan.frames = 3;
	std::vector<uint32_t> captured;
	for (uint32_t frame = 0; frame < 12; ++frame) {
		if (Capture::Captured(plan, frame)) captured.push_back(frame);
	}
	Check(captured == std::vector<uint32_t> {0, 2, 4}, "the first listed frame is copied, then one in every, for frames frames");
	plan.every = 1;
	Check(Capture::Captured(plan, 0) && Capture::Captured(plan, 2) && !Capture::Captured(plan, 3),
	      "a period of one copies consecutive frames");
	Check(!Capture::On(), "the capture is off without KYTY_HANG_CAPTURE");

	if (g_failures != 0) return 1;
	std::printf("kyty_shim_hang_capture: ok\n");
	return 0;
}
