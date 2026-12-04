#ifndef ANYPS5_RENDERER_VULKAN_RESULT_H_
#define ANYPS5_RENDERER_VULKAN_RESULT_H_

// Result classification for the timeline-semaphore waits. Kept free of Vulkan
// headers so the policy can be unit tested on a CPU-only host.
//
// The numeric values are the Vulkan API values (VK_SUCCESS == 0,
// VK_NOT_READY == 1, VK_TIMEOUT == 2, VK_ERROR_DEVICE_LOST == -4). A device
// loss is a hardware/driver fault and must never be reported as an emulator
// "not implemented" path: once the context is lost every further submission
// would fail as well.

#include <cstdint>

namespace Libs::Graphics::VulkanResult {

enum class Kind : uint8_t { Success, NotReady, Timeout, DeviceLost, Error };

[[nodiscard]] constexpr Kind Classify(int result) noexcept {
	switch (result) {
		case 0: return Kind::Success;
		case 1: return Kind::NotReady;
		case 2: return Kind::Timeout;
		case -4: return Kind::DeviceLost;
		default: return Kind::Error;
	}
}

[[nodiscard]] constexpr bool IsDeviceLost(Kind kind) noexcept {
	return kind == Kind::DeviceLost;
}

[[nodiscard]] constexpr const char* Name(Kind kind) noexcept {
	switch (kind) {
		case Kind::Success: return "success";
		case Kind::NotReady: return "not ready";
		case Kind::Timeout: return "timeout";
		case Kind::DeviceLost: return "device lost";
		case Kind::Error: return "error";
	}
	return "unknown";
}

} // namespace Libs::Graphics::VulkanResult

#endif // ANYPS5_RENDERER_VULKAN_RESULT_H_
