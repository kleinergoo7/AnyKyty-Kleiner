#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_HOSTIMPORTPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_HOSTIMPORTPOLICY_H_

#include <cstdint>

namespace Libs::Graphics {

enum class HostImportPath : std::uint8_t {
	None,
	HostPointer,
	DmaBuf,
};

struct HostImportCapabilities {
	bool host_pointer     = false; // VK_EXT_external_memory_host can import a buffer read by device address
	bool dma_buf          = false; // VK_EXT_external_memory_dma_buf is enabled for this device
	bool dma_buf_exporter = false; // /dev/udmabuf was opened successfully
};

// DMA-BUF is preferred: it exports the guest memfd pages directly, while a host pointer
// import asks RADV to pin an arbitrary userspace mapping. The latter is the path that keeps
// returning "the driver refused to import its host pages" on the Polaris stack.
[[nodiscard]] inline constexpr HostImportPath PreferredHostImport(HostImportCapabilities capabilities) noexcept {
	if (capabilities.dma_buf && capabilities.dma_buf_exporter) return HostImportPath::DmaBuf;
	if (capabilities.host_pointer) return HostImportPath::HostPointer;
	return HostImportPath::None;
}

[[nodiscard]] inline constexpr bool HostImportAvailable(HostImportCapabilities capabilities) noexcept {
	return PreferredHostImport(capabilities) != HostImportPath::None;
}

static_assert(PreferredHostImport({}) == HostImportPath::None);
static_assert(PreferredHostImport({.host_pointer = true}) == HostImportPath::HostPointer);
static_assert(PreferredHostImport({.dma_buf = true}) == HostImportPath::None);
static_assert(PreferredHostImport({.dma_buf = true, .dma_buf_exporter = true}) == HostImportPath::DmaBuf);
static_assert(PreferredHostImport({.host_pointer = true, .dma_buf = true, .dma_buf_exporter = true}) ==
              HostImportPath::DmaBuf);

} // namespace Libs::Graphics

#endif
