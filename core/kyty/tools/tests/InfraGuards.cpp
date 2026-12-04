// CPU-only tests for the two small policy helpers used by the GPU renderer.
// They intentionally do not include Vulkan or link kyty_gpu.

#include "core/kyty/graphics/host_gpu/renderer/dispatchGuard.h"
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
	TestVulkanResult();
	return 0;
}
