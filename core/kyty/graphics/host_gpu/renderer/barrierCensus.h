#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BARRIERCENSUS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BARRIERCENSUS_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>

namespace Libs::Graphics::BarrierCensus {

[[nodiscard]] bool Enabled() noexcept;

void Note(const void* stream, uint64_t commands, vk::PipelineStageFlags src_stages, vk::PipelineStageFlags dst_stages,
          uint32_t memory_count, const vk::MemoryBarrier* memory, uint32_t buffer_count,
          const vk::BufferMemoryBarrier* buffers, uint32_t image_count, const vk::ImageMemoryBarrier* images) noexcept;
void Note(const void* stream, uint64_t commands, const vk::DependencyInfo& dependency) noexcept;
void NoteSkipped(uint32_t site) noexcept;

}

#endif
