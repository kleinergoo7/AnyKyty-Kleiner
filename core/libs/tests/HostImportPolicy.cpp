#include "graphics/host_gpu/renderer/cache/hostImportPolicy.h"

#include <cstdio>
#include <cstdlib>
#include <source_location>

using Libs::Graphics::HostImportAvailable;
using Libs::Graphics::HostImportCapabilities;
using Libs::Graphics::HostImportPath;
using Libs::Graphics::PreferredHostImport;

namespace {

void Require(bool condition, std::source_location location = std::source_location::current()) {
	if (!condition) {
		std::fprintf(stderr, "host import policy check failed at %s:%u\n", location.file_name(),
		             static_cast<unsigned>(location.line()));
		std::abort();
	}
}

} // namespace

int main() {
	Require(PreferredHostImport({}) == HostImportPath::None);
	Require(!HostImportAvailable({}));

	Require(PreferredHostImport({.host_pointer = true}) == HostImportPath::HostPointer);
	Require(HostImportAvailable({.host_pointer = true}));

	// The extension alone is not enough: the exporter has to have opened.
	Require(PreferredHostImport({.dma_buf = true}) == HostImportPath::None);
	Require(!HostImportAvailable({.dma_buf = true}));

	Require(PreferredHostImport({.dma_buf = true, .dma_buf_exporter = true}) == HostImportPath::DmaBuf);
	Require(HostImportAvailable({.dma_buf = true, .dma_buf_exporter = true}));

	// DMA-BUF wins over a host pointer even when both are available.
	Require(PreferredHostImport({.host_pointer = true, .dma_buf = true, .dma_buf_exporter = true}) ==
	        HostImportPath::DmaBuf);
	std::printf("host import policy: ok\n");
	return 0;
}
