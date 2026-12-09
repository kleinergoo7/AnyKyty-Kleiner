#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_IMAGETRACE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_IMAGETRACE_H_

#include "common/common.h"

#include <cstdint>

namespace Libs::Graphics {

class CaptureReadback;
class Image;

// Opt-in, observational trace for a guest image's native identity, aliasing,
// lifetime and barrier state.  It exists to answer one question without a
// debugger: when a sampled shader read disagrees with the producer that wrote
// the same guest image, did it read the same Vulkan image, the same allocation
// generation, the same view, and was a storage-write -> shader-read barrier
// emitted in between?
//
// All output is gated by KYTY_IMAGE_TRACE.  With the variable unset every
// function below is a single predictable branch and no formatting, allocation
// or file I/O happens.  The trace never changes image contents, layouts or
// bindings.
//
// Environment:
//   KYTY_IMAGE_TRACE=1          enable the trace
//   KYTY_IMAGE_TRACE_ALL=1      trace every image, not just the target ranges
//   KYTY_IMAGE_TRACE_ADDR=a[,b] comma/semicolon/space separated guest addresses
//                               (default 0xfbd7e10000, the count image)
//   KYTY_IMAGE_TRACE_READBACK=1 request a GPU readback of the target image when
//                               a sampled shader binds it
//   KYTY_IMAGE_TRACE_DIR=path   output directory for readback bytes and the
//                               manifest (default /tmp/opencode/kyty-image-trace)
namespace ImageTrace {

[[nodiscard]] bool Enabled();
[[nodiscard]] bool EnabledFor(uint64_t address, uint64_t size);
[[nodiscard]] bool ReadbackEnabled();
[[nodiscard]] const char* Directory();

void NoteImageCreated(const Image& image);
void NoteImageDestroyed(const Image& image);
void NoteImageResolved(const char* path, uint64_t address, uint64_t size, uint32_t image_index,
                       uint64_t serial, bool inserted, uint32_t binding_type, uint32_t overlaps,
                       const char* detail);
void NoteView(const Image& image, uint32_t view_type, int32_t format, uint32_t base_level,
              uint32_t level_count, uint32_t base_layer, uint32_t layer_count, bool storage,
              bool created);
void NoteBarrier(const Image& image, bool emitted, uint32_t count, uint64_t src_stage,
                 uint64_t src_access, uint64_t dst_stage, uint64_t dst_access,
                 uint32_t old_layout, uint32_t new_layout);
void NoteWriter(Image& image, uint64_t shader_hash, uint32_t stage, const char* kind);
void NoteUpload(const Image& image, uint64_t bytes);
void NoteCpuInvalidate(const Image& image, uint64_t address, uint64_t size, bool partial);
void NoteBind(const Image& image, bool storage, uint64_t shader_hash, uint32_t stage,
              const char* binding_state, const char* first_state, const char* last_writer);
void MaybeRequestReadback(Image& image, CaptureReadback& capture, uint64_t shader_hash,
                          uint32_t stage);
void DrainReadbacks(CaptureReadback& readback);

} // namespace ImageTrace

} // namespace Libs::Graphics

#endif
