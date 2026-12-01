#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_PRECOMPILENOTICE_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_PRECOMPILENOTICE_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>

namespace Libs::Graphics {

struct PrecompileNotice {
	bool        visible         = false;
	uint32_t    waiting_threads = 0;
	uint32_t    seconds         = 0;
	uint64_t    waiting_hash    = 0;
	uint32_t    hash_seconds    = 0;
	const char* cause           = nullptr;
	const char* why             = nullptr;
};

void ShowPrecompileNotice(const PrecompileNotice& notice);
void HidePrecompileNotice();

struct ManifestProgress {
	uint32_t done      = 0;
	uint32_t total     = 0;
	uint32_t pipelines = 0;
	uint32_t shaders   = 0;
	uint64_t cached     = 0;
	uint64_t translated = 0;
	uint64_t compiled   = 0;
};

void ShowManifestProgress(const ManifestProgress& progress);
void MarkGameRunning();
void HideManifestProgress();
[[nodiscard]] bool ManifestProgressVisible() noexcept;

}

#endif
