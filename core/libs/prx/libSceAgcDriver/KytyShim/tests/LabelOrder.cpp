#include "graphics/guest_gpu/labelOrder.h"

#include <cstdio>

namespace {

using namespace Libs::Graphics;
using LabelOrder::Facts;
using LabelOrder::Reason;
using LabelOrder::Route;

int g_failures = 0;

void Check(bool condition, const char* what) {
	if (!condition) {
		std::fprintf(stderr, "FAILED: %s\n", what);
		++g_failures;
	}
}

void LabelRoutes() {
	const Facts plain {.deferable = true, .clock = true};
	const Facts gpu {.deferable = true, .gpu_page = true, .around_enabled = true};
	const Facts clock {.deferable = true, .gpu_page = true, .around_enabled = true, .clock = true};
	const Facts disabled {.deferable = true, .gpu_page = true};
	Check(LabelOrder::Current(plain) == Route::Defer, "a clock on a clean page is sampled at completion");
	Check(LabelOrder::Current(gpu) == Route::TryGpu && LabelOrder::DrainReason(gpu) == Reason::GpuLabelUnavailable,
	      "an immediate label on a GPU-written page attempts GPU ordering before draining");
	Check(LabelOrder::Current(clock) == Route::Drain && LabelOrder::DrainReason(clock) == Reason::Clock,
	      "a clock on a GPU-written page is sampled after the producer completes");
	Check(LabelOrder::Current(disabled) == Route::Drain && LabelOrder::DrainReason(disabled) == Reason::AroundOff,
	      "an immediate label on a GPU-written page drains when GPU ordering is disabled");
	Check(LabelOrder::Current({}) == Route::Drain && LabelOrder::DrainReason({}) == Reason::NotDeferable,
	      "a non-deferable label drains without attempting GPU ordering");
}

}

int main() {
	LabelRoutes();
	if (g_failures != 0) {
		return 1;
	}
	std::puts("kyty_shim_label_order: ok");
	return 0;
}
