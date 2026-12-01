#include "graphics/presentation/blockingNoticeGate.h"
#include "graphics/presentation/precompileNotice.h"
#include "prx/libSceAgcDriver/KytyShim/src/CompileNotice.hpp"

#include <chrono>
#include <cstdio>
#include <optional>

namespace {

using namespace Libs::Graphics;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

int g_failures = 0;

void Check(bool condition, const char* what) {
	if (condition) return;
	std::printf("kyty_shim_compile_notice_blocking: FAILED %s\n", what);
	g_failures++;
}

struct Drawn {
	bool        shown = false;
	std::size_t rects = 0;
};

Drawn Lay(bool loading) {
	AgcDriver::OverlayLayout layout;
	Drawn                    drawn;
	drawn.shown = KytyShim::CompileNotice::LayOut(layout, VkExtent2D {1920, 1080}, loading);
	drawn.rects = layout.rects.size();
	return drawn;
}

bool Visible() {
	return (KytyShim::CompileNotice::Revision() & 1u) != 0;
}

void Publish(const std::optional<PrecompileNotice>& notice) {
	if (notice) ShowPrecompileNotice(*notice);
	else HidePrecompileNotice();
}

BlockingWait Wait(uint32_t threads, Clock::time_point since, uint64_t hash = 0, const char* cause = nullptr) {
	return {.threads = threads, .since = since, .hash = hash, .hash_since = since, .cause = cause, .why = cause != nullptr ? "generic" : nullptr};
}

}

extern "C" int RunKytyCompileNoticeBlockingTest() {
	const auto t0 = Clock::now();
	BlockingNoticeGate gate;

	Check(!Visible() && !Lay(true).shown && !Lay(false).shown, "nothing is drawn before any work");

	ShowManifestProgress({.done = 3, .total = 10, .pipelines = 7, .shaders = 2, .cached = 1, .translated = 1, .compiled = 1});
	Check(Visible() && Lay(true).shown, "the loading screen shows the startup preparation");
	const auto loading_only = Lay(true);
	Check(!Lay(false).shown, "the preparation is not drawn once the screen is not the loading screen");

	Publish(gate.Update(t0 + 100ms, Wait(1, t0, 0xabcdef, "graphics-wait")));
	Check(Lay(true).rects == loading_only.rects, "a short wait during loading changes nothing on the loading screen");
	Publish(gate.Update(t0 + 700ms, Wait(1, t0 + 100ms, 0xabcdef, "graphics-wait")));
	const auto loading_blocked = Lay(true);
	Check(loading_blocked.shown && loading_blocked.rects > loading_only.rects, "a blocking wait adds its lines to the loading screen");
	Publish(gate.Update(t0 + 1200ms, Wait(0, t0)));
	Publish(gate.Update(t0 + 2500ms, Wait(0, t0)));
	Check(!gate.Active(), "the loading-time notice has ended");

	MarkGameRunning();
	ShowManifestProgress({.done = 4, .total = 10, .pipelines = 6, .shaders = 2, .cached = 1, .translated = 1, .compiled = 2});
	Check(!Visible(), "a preparation running while the game is on makes no notice");
	Check(!Lay(false).shown, "a preparation running while the game is on draws nothing");

	Clock::time_point base = t0 + 10s;
	uint32_t          shown_by_background = 0;
	for (int step = 0; step < 100; ++step) {
		const auto now = base + std::chrono::milliseconds(step * 100);
		const auto notice = gate.Update(now, Wait(0, base));
		if (notice) ++shown_by_background;
		Publish(notice);
		ShowManifestProgress({.done = static_cast<uint32_t>(4 + step / 10), .total = 40, .pipelines = 30, .shaders = 5, .cached = 3, .translated = 3, .compiled = 9});
	}
	Check(shown_by_background == 0, "background, ahead and prepared compiles never reach the notice");
	Check(!Visible() && !Lay(false).shown, "ten seconds of background compiles leave the screen clean");

	base = t0 + 30s;
	Publish(gate.Update(base + 300ms, Wait(1, base, 0x1234, "graphics-sync")));
	Check(!Visible() && !Lay(false).shown, "a wait of 0.3 s is not shown");
	Publish(gate.Update(base + 600ms, Wait(1, base, 0x1234, "graphics-sync")));
	Check(Visible() && Lay(false).shown, "a draw that has waited 0.6 s for a compile is shown");

	Publish(gate.Update(base + 2100ms, Wait(1, base, 0x1234, "graphics-sync")));
	Publish(gate.Update(base + 4000ms, Wait(1, base, 0x1234, "graphics-sync")));
	const auto blocked = Lay(false);
	ShowManifestProgress({.done = 9, .total = 40, .pipelines = 30, .shaders = 5, .cached = 3, .translated = 3, .compiled = 9});
	const auto with_background = Lay(false);
	Check(with_background.shown && with_background.rects == blocked.rects,
	      "counters of work that does not block stay out of the notice while the game waits");

	const auto hashless_gate = [&] {
		BlockingNoticeGate other;
		return other.Update(base + 700ms, Wait(1, base));
	}();
	Check(hashless_gate.has_value() && hashless_gate->waiting_hash == 0, "an unnamed wait is a notice without a shader line");
	const auto named = gate.Update(base + 4050ms, Wait(1, base, 0x1234, "graphics-sync"));
	Check(named && named->waiting_hash == 0x1234 && named->seconds == 4 && named->hash_seconds == 4 && named->waiting_threads == 1,
	      "the notice carries the hash, the time waited and the number of waiting threads");
	Check(named && named->cause != nullptr && named->why != nullptr, "the notice carries the stall cause");

	Publish(gate.Update(base + 4100ms, Wait(1, base, 0x1234, "graphics-sync")));
	const auto lingering = gate.Update(base + 4600ms, Wait(0, base));
	Check(lingering && lingering->waiting_threads == 0 && lingering->seconds == 4, "the notice stays briefly when the wait ends");
	Publish(lingering);
	Check(Visible() && Lay(false).shown, "the notice is still drawn just after the wait ends");
	const auto gone = gate.Update(base + 5200ms, Wait(0, base));
	Check(!gone.has_value() && !gate.Active(), "the notice is over one second after the wait ended");
	Publish(gone);
	Check(!Visible() && !Lay(false).shown, "nothing is drawn after the notice ends");

	Publish(gate.Update(base + 6000ms, Wait(1, base + 5900ms, 0x99, "compute-sync")));
	Check(!Visible(), "a new short wait starts again from zero");
	Publish(gate.Update(base + 6700ms, Wait(1, base + 5900ms, 0x99, "compute-sync")));
	Check(Visible(), "a new wait is shown when it lasts");
	Publish(gate.Update(base + 7000ms, Wait(0, base)));
	Publish(gate.Update(base + 8000ms, Wait(0, base)));
	Check(!Visible() && !Lay(false).shown, "the screen is clean again");

	HideManifestProgress();
	if (g_failures != 0) return 1;
	std::printf("kyty_shim_compile_notice_blocking: ok\n");
	return 0;
}
