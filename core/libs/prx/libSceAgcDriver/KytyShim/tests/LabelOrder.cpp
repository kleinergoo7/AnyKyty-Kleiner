#include "graphics/guest_gpu/labelOrder.h"

#include <cstdint>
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

Facts FromBits(unsigned bits) {
	return {.deferable         = (bits & 1u) != 0,
	        .tracked_page      = (bits & 2u) != 0,
	        .around_enabled    = (bits & 4u) != 0,
	        .gpu_label_written = (bits & 8u) != 0};
}

bool Reference(const Facts& facts, bool* gpu_ordered) {
	const bool gpu_page = facts.deferable && facts.tracked_page;
	*gpu_ordered        = gpu_page && facts.around_enabled && facts.gpu_label_written;
	return facts.deferable && (!gpu_page || *gpu_ordered);
}

void EveryDrainHasAReason() {
	for (unsigned bits = 0; bits < 16; bits++) {
		const auto facts        = FromBits(bits);
		bool       gpu_ordered  = false;
		const bool non_draining = Reference(facts, &gpu_ordered);
		const auto route        = LabelOrder::Current(facts);
		Check((route != Route::Drain) == non_draining, "the route differs from the rule of ExecuteReleaseMem");
		Check((route == Route::GpuOrdered) == (non_draining && gpu_ordered), "wrong kind of label order");
		Check((LabelOrder::DrainReason(facts) == Reason::Other) == non_draining,
		      "a drain without a reason, or a reason without a drain");
	}
	Check(LabelOrder::Current({.deferable = true, .tracked_page = true, .around_enabled = true, .gpu_label_written = true}) ==
	          Route::GpuOrdered,
	      "a label on a GPU-written page accepted by WriteGpuLabel is not ordered on GPU");
	Check(LabelOrder::DrainReason({.deferable = true, .tracked_page = true, .around_enabled = true}) ==
	          Reason::GpuLabelRejected,
	      "a label rejected by WriteGpuLabel is not named so");
	Check(LabelOrder::DrainReason({.deferable = true, .tracked_page = true}) == Reason::AroundOff,
	      "a label on a GPU-written page with writes around off is not named so");
	Check(LabelOrder::DrainReason({.deferable = false}) == Reason::NotDeferable,
	      "a non-deferable label is not named so");
}

}

int main() {
	EveryDrainHasAReason();
	if (g_failures != 0) {
		return 1;
	}
	std::puts("kyty_shim_label_order: ok");
	return 0;
}
