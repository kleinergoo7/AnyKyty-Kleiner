#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_GRAPHICSDEFECTS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_GRAPHICSDEFECTS_H_

#include <chrono>
#include <cstdint>
#include <string>

namespace Libs::Graphics::GraphicsDefects {

enum class Kind : uint8_t { PreRasterization, FragmentShader, Whole, Count };

void               NoteDrawing();
[[nodiscard]] bool Drawing();
void               Note(Kind kind, const char* origin, std::chrono::steady_clock::duration elapsed, uint64_t shader);
[[nodiscard]] uint64_t    Count(Kind kind);
[[nodiscard]] uint64_t    Total();
[[nodiscard]] std::string Summary();

}

#endif
