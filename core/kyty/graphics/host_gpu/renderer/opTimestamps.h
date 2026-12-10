#ifndef KYTY_GRAPHICS_HOST_GPU_RENDERER_OP_TIMESTAMPS_H_
#define KYTY_GRAPHICS_HOST_GPU_RENDERER_OP_TIMESTAMPS_H_

#include "graphics/host_gpu/renderer/commandRecorder.h"

#include <cstdint>
#include <cstdio>

namespace Libs::Graphics {

struct GraphicContext;

namespace OpTimestamps {

// Per-op GPU timestamp attribution (env KYTY_GPU_OP_TIMESTAMPS=1).
//
// Record-time breadcrumbs cannot say which already-submitted op is
// executing when the GPU wedges (Class R): markers are written on the host
// at submit time. This component brackets selected ops (compute dispatches
// and indirect dispatches) with vkCmdWriteTimestamp pairs recorded into
// the same streams. A sampler periodically reads availability: the pair
// whose start timestamp resolved but whose end has not is the op currently
// executing on the GPU; if it stays pending for seconds it is the wedging
// op, identified by the side table written at record time. Queries are
// never recycled (monotonic allocation, 1M pairs), so no reset races with
// in-flight streams. All entry points are no-ops when disabled.

inline constexpr uint32_t kInvalid = UINT32_MAX;

[[nodiscard]] bool Enabled();

// Allocate a pair and record its description (record-time thread).
[[nodiscard]] uint32_t Alloc(const GraphicContext& graphics, const char* kind, uint64_t shader_hash,
                             uint64_t tick, uint32_t x, uint32_t y, uint32_t z);

// Record the start (end=false) or end (end=true) timestamp into the stream.
void Stamp(const CommandRecorder& buffer, uint32_t pair, bool end);

// Sampler-thread periodic check; logs a wedge candidate when one pair's
// end stays unresolved while its start resolved.
void Sample();

// Dump availability + descriptions around the first pending pair.
void Dump(std::FILE* out);

}  // namespace OpTimestamps
}  // namespace Libs::Graphics

#endif
