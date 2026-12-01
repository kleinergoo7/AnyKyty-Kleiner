#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_GRAPHICSDEFECTS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_GRAPHICSDEFECTS_H_

#include <chrono>
#include <cstdint>
#include <span>
#include <string>

namespace Libs::Graphics::GraphicsDefects {

enum class Kind : uint8_t { PreRasterization, FragmentShader, Whole, Count };

using Report = void (*)(uint32_t kind, uint64_t shader) noexcept;

void               SetReport(Report report);
void               NoteDrawing();
[[nodiscard]] bool Drawing();
void               Note(Kind kind, const char* origin, std::chrono::steady_clock::duration elapsed, uint64_t shader,
                        std::span<const uint64_t> modules = {});
void               NoteTranslation(bool fragment, std::chrono::steady_clock::duration elapsed, uint64_t shader,
                                   uint64_t module, uint64_t plain);
[[nodiscard]] uint64_t    Count(Kind kind);
[[nodiscard]] uint64_t    Total();
[[nodiscard]] std::string Summary();

}

#endif
