#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PROGRAMPROBE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PROGRAMPROBE_H_

#include <cstdint>

namespace Libs::Graphics::ProgramProbe {

[[nodiscard]] bool On() noexcept;
void               AtFlip();
[[nodiscard]] bool Drop(uint64_t ps_hash, bool candidate) noexcept;
[[nodiscard]] bool FirstSight(uint64_t ps_hash);
[[nodiscard]] uint32_t Number(uint64_t ps_hash);

}

#endif
