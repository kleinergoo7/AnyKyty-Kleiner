// CPU-only tests for the two small policy helpers used by the GPU renderer.
// They intentionally do not include Vulkan or link kyty_gpu.

#include "core/kyty/graphics/host_gpu/renderer/dispatchGuard.h"
#include "core/kyty/graphics/host_gpu/renderer/pipeline/descriptorHeapPolicy.h"
#include "core/kyty/graphics/host_gpu/renderer/vulkanResult.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

void Require(bool condition, const char* message) {
	if (!condition) {
		std::fprintf(stderr, "%s\n", message);
		std::exit(1);
	}
}

void TestDispatchGuard() {
	using namespace Libs::Graphics::DispatchGuard;

	const uint32_t amd[3] {0x7fffffffu, 65535u, 65535u};
	const auto limits = MakeLimits(amd);
	Require(limits.axis[0] == MaxGroupsPerAxis, "the AMD INT32_MAX X limit was not reduced");
	Require(limits.axis[1] == 65535u && limits.axis[2] == 65535u, "a smaller device limit was raised");
	Require(limits.total == MaxGroupsPerDispatch, "the per-dispatch budget changed");

	Require(Fits(0, 0, 0, limits), "an empty dispatch was rejected");
	Require(Fits(5, 5, 33, limits), "an ordinary dispatch was rejected");
	Require(Fits(MaxGroupsPerAxis, 1, 1, limits), "the per-axis limit was rejected");
	Require(!Fits(MaxGroupsPerAxis + 1, 1, 1, limits), "a group count over the X policy bound was accepted");
	Require(!Fits(1, 65536, 1, limits), "a group count over the device Y limit was accepted");
	Require(!Fits(MaxGroupsPerAxis, 2, 1, limits), "a dispatch over the total budget was accepted");
	Require(Fits(1u << 17u, 1, 1, limits), "a 128k-group image pass was rejected");

	// The product check must not overflow or require 64-bit GPU arithmetic.
	Require(!Fits(0xffffffffu, 0xffffffffu, 0xffffffffu, limits), "a garbage indirect count was accepted");
}

void TestDescriptorHeapPolicy() {
	using namespace Libs::Graphics::DescriptorHeapPolicy;

	// The log that triggered the fix: GPU 28041, submitted 28042, current
	// 28043, and two transient pools retired at the unsubmitted tick 28043.
	const Ticks live {28041, 28042, 28043};
	Require(!Waitable(28043, live), "an unsubmitted pool was considered waitable");
	Require(!Waitable(28041, live), "a reached pool was considered waitable");
	Require(Waitable(28042, live), "a submitted, unreached pool was not waitable");
	Require(Unsubmitted(28043, live), "the current tick was not reported as unsubmitted");

	// Transient reuse needs both a completed tick and a pool that holds the
	// demanded layout.
	Require(!Reusable(true, 28043, live), "an unsubmitted pool was reused");
	Require(Reusable(true, 28041, live), "a completed transient pool was not reusable");
	Require(!Reusable(false, 28041, live), "a pool without the layout was reused");

	// The old bug: pressure with zero one-shot images returned "no pressure",
	// so the boundary never submitted the recording buffer.
	constexpr uint64_t Budget = 1u << 20u;
	Require(ShouldRetireAtBoundary(true, 0, Budget), "pressure without a one-shot pool did not request retirement");
	Require(!ShouldRetireAtBoundary(false, 0, Budget), "idle heap requested retirement");
	Require(ShouldRetireAtBoundary(false, Budget, Budget), "the one-shot budget did not request retirement");
	Require(BoundaryRetirementCount(true, 0) == 1, "pressure without sampled images returned no reason to retire");
	Require(BoundaryRetirementCount(false, 0) == 0, "idle heap returned a retirement reason");
	Require(BoundaryRetirementCount(true, 1234) == 1234, "the outstanding sampled images were not reported");
	Require(PressureFallbackMaxSets == 1, "the pressure fallback was not bounded to one set");
}

void TestVulkanResult() {
	using namespace Libs::Graphics::VulkanResult;
	Require(Classify(0) == Kind::Success, "VK_SUCCESS was misclassified");
	Require(Classify(1) == Kind::NotReady, "VK_NOT_READY was misclassified");
	Require(Classify(2) == Kind::Timeout, "VK_TIMEOUT was misclassified");
	Require(Classify(-4) == Kind::DeviceLost, "VK_ERROR_DEVICE_LOST was misclassified");
	Require(Classify(-1) == Kind::Error, "VK_ERROR_OUT_OF_HOST_MEMORY was misclassified");
	Require(IsDeviceLost(Classify(-4)), "device loss was not recognised");
	Require(!IsDeviceLost(Classify(2)), "a timeout was treated as device loss");
}

} // namespace

int main() {
	TestDispatchGuard();
	TestDescriptorHeapPolicy();
	TestVulkanResult();
	return 0;
}
