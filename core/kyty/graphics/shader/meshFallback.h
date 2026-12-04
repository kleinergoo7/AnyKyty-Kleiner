#ifndef KTY_MESH_FALLBACK_H_
#define KTY_MESH_FALLBACK_H_

// Mesh-as-compute design note.
// One compute workgroup per (mesh group, instance row) runs the guest mesh body
// into Private/Workgroup scratch. Lane 0 of each workgroup writes a record block
// {actual vertex/primitive counts, prim corner indices, layer/viewport, cull bit,
// per-vertex clip/cull distances} plus a 16-byte VkDrawIndirectCommand. Records
// are linearized as instance * groups + group; that linear index is also the
// command's firstInstance, so gl_InstanceIndex in the readback VS selects the
// block while the guest still sees firstInstance + workgroup.y. Only the guest
// cull bit discards a primitive; extra vertices beyond the actual count are
// clipped out by the VS. Counts are clamped to the allocated capacity as a
// safety net and the clamp is flagged in the record header. Task payload
// emulation (indirect mesh draws) is intentionally skipped with a diagnostic:
// the compute path cannot reproduce a dynamic task->mesh group expansion.

#include <algorithm>
#include <cstdint>
#include <limits>

namespace Libs::Graphics::MeshFallback {

// Layout of one workgroup block written by the mesh-as-compute pass and read by
// the generated readback vertex shader. All words are 32-bit.
inline constexpr uint32_t HeaderWords        = 16;
inline constexpr uint32_t WVertexCount      = 0;
inline constexpr uint32_t WPrimitiveCount   = 1;
inline constexpr uint32_t WMaxPrimitives    = 2;
inline constexpr uint32_t WCornerCount      = 3;
inline constexpr uint32_t WVertexStride     = 4;
inline constexpr uint32_t WPrimitiveStride  = 5;
inline constexpr uint32_t WVertexBase       = 6;
inline constexpr uint32_t WPrimitiveBase    = 7;
inline constexpr uint32_t WBlockWords       = 8;
inline constexpr uint32_t WMaxVertices      = 9;
inline constexpr uint32_t WClamped          = 14;

// Spare header words used as a per-group VkDrawIndirectCommand. Lane 0 of each
// compute workgroup writes {vertexCount, instanceCount, firstVertex,
// firstInstance} here, so a single drawIndirect multi-draw can read the actual
// primitive count produced by the mesh program instead of a max-capacity guess.
inline constexpr uint32_t WDrawVertexCount   = 10;
inline constexpr uint32_t WDrawInstanceCount = 11;
inline constexpr uint32_t WDrawFirstVertex   = 12;
inline constexpr uint32_t WDrawFirstInstance = 13;
inline constexpr uint32_t DrawArgsWords      = 4;

// A small host-written control prefix precedes the record blocks in the same
// stream-arena allocation. It carries the per-dispatch group/instance split and
// the layer/viewport window, which the compute writer needs to linearize a
// (group, instance) pair but which are not compile-time constants.
inline constexpr uint32_t ControlWords    = 8;
inline constexpr uint32_t CGroupCount     = 0;
inline constexpr uint32_t CInstanceCount  = 1;
inline constexpr uint32_t CMaxLayers      = 2;
inline constexpr uint32_t CMaxViewports   = 3;
// Absolute guest layer base (max base_layer across active attachments) and the
// number of viewports actually configured for this draw.
inline constexpr uint32_t CLayerBase       = 4;
inline constexpr uint32_t CActiveViewports = 5;
// Layered draws only: bit 0 says the draw has a layer window, bit 1 says that
// window is non-empty. An empty intersection culls every layered primitive.
inline constexpr uint32_t CLayered          = 6;
inline constexpr uint32_t CLayerWindowValid = 7;

static_assert(DrawArgsWords == 4u);
static_assert(WDrawFirstInstance + 1u <= HeaderWords);
static_assert(WClamped < HeaderWords);
static_assert(DrawArgsWords * sizeof(uint32_t) == 16u);
static_assert(ControlWords > CLayerWindowValid);

// Byte offset of group's indirect args inside the stream-arena record block,
// and the stride between consecutive groups' args.
constexpr uint64_t DrawArgsOffset(uint32_t block_words, uint32_t group) {
	return (uint64_t {group} * block_words + WDrawVertexCount) * sizeof(uint32_t);
}
constexpr uint64_t DrawArgsStride(uint32_t block_words) {
	return uint64_t {block_words} * sizeof(uint32_t);
}
constexpr uint32_t RecordIndex(uint32_t group, uint32_t instance, uint32_t groups_per_instance) {
	const auto index = uint64_t {instance} * groups_per_instance + group;
	return static_cast<uint32_t>(std::min<uint64_t>(index, std::numeric_limits<uint32_t>::max()));
}
static_assert(RecordIndex(2u, 3u, 4u) == 14u);

inline constexpr uint32_t PrimitiveStride   = 6;
inline constexpr uint32_t PrimitiveWord0    = 0;
inline constexpr uint32_t PrimitiveWord1    = 1;
inline constexpr uint32_t PrimitiveWord2    = 2;
inline constexpr uint32_t PrimitiveLayer    = 3;
inline constexpr uint32_t PrimitiveFlags    = 4;
inline constexpr uint32_t PrimitiveViewport = 5;
inline constexpr uint32_t PrimitiveCulled   = 1u << 0;

// Per-vertex ClipDistance/CullDistance scalars follow the vec4 position and
// parameter words in each vertex record, in ascending output-index order.
inline constexpr uint32_t VertexDistanceBase(uint32_t position_and_params) {
	return position_and_params * 4u;
}

inline constexpr uint32_t UnusedVertex = 0xFFFFFFFFu;

// Push-constant range carrying the record-buffer device address. Modern upstream
// keeps PushData at 32 dwords (128 bytes), so the address lives in a second,
// non-overlapping push range rather than in spare guest push dwords.
inline constexpr uint32_t RecordPushOffset = 128;
inline constexpr uint32_t RecordPushSize   = 8;
inline constexpr uint32_t RecordPushDwords = RecordPushSize / sizeof(uint32_t);

struct Layout {
	uint32_t vertex_words   = 0;
	uint32_t max_vertices   = 0;
	uint32_t max_primitives = 0;
	uint32_t corners        = 3;
	uint32_t vertex_base    = HeaderWords;
	uint32_t primitive_base = 0;
	uint32_t block_words    = 0;
	uint32_t clip_distances = 0;
	uint32_t cull_distances = 0;
};

// `position_and_params` is the number of 4-word vertex outputs: position plus
// each parameter. Clip/cull distances are scalar floats appended per vertex.
constexpr Layout MakeLayout(uint32_t position_and_params, uint32_t max_vertices,
                            uint32_t max_primitives, uint32_t corners,
                            uint32_t clip_distances = 0u, uint32_t cull_distances = 0u) {
	Layout l {};
	l.max_vertices   = max_vertices;
	l.max_primitives = max_primitives;
	l.corners        = corners != 0u ? corners : 3u;
	l.clip_distances = clip_distances;
	l.cull_distances = cull_distances;
	l.vertex_base    = HeaderWords;
	// Guest-declared capacities can overflow 32-bit arithmetic. Reject such a
	// layout outright (block_words == 0) instead of saturating the two fields
	// independently, which would invert the primitive_base < block_words
	// invariant and make the host allocate a huge record buffer for an empty
	// draw. All products are bounds-checked in 64-bit before being performed.
	const uint64_t max_word = std::numeric_limits<uint32_t>::max();
	const uint64_t vertex_words =
	    uint64_t {position_and_params} * 4u + uint64_t {clip_distances} + cull_distances;
	if (vertex_words > max_word ||
	    (vertex_words != 0u && uint64_t {max_vertices} > (max_word - HeaderWords) / vertex_words)) {
		return l;
	}
	const uint64_t primitive_base = uint64_t {HeaderWords} + uint64_t {max_vertices} * vertex_words;
	if (uint64_t {max_primitives} > (max_word - primitive_base) / PrimitiveStride) {
		return l;
	}
	const uint64_t block_words = primitive_base + uint64_t {max_primitives} * PrimitiveStride;
	l.vertex_words   = static_cast<uint32_t>(vertex_words);
	l.primitive_base = static_cast<uint32_t>(primitive_base);
	l.block_words    = static_cast<uint32_t>(block_words);
	return l;
}

// Representative layout: the per-group args must fit a 16-byte command and be
// spaced by at least one command, and the header must stay ahead of vertex data.
static_assert(MakeLayout(1u, 4u, 8u, 3u).vertex_base == HeaderWords);
static_assert(DrawArgsStride(MakeLayout(1u, 4u, 8u, 3u).block_words) >= 16u);
static_assert(MakeLayout(1u, 4u, 8u, 3u, 2u, 1u).vertex_words == 7u);
static_assert(VertexDistanceBase(2u) == 8u);

} // namespace Libs::Graphics::MeshFallback

#endif
