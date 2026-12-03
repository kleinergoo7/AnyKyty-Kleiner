#ifndef KTY_MESH_FALLBACK_H_
#define KTY_MESH_FALLBACK_H_

#include <cstdint>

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

inline constexpr uint32_t PrimitiveStride = 5;
inline constexpr uint32_t PrimitiveWord0  = 0;
inline constexpr uint32_t PrimitiveWord1  = 1;
inline constexpr uint32_t PrimitiveWord2  = 2;
inline constexpr uint32_t PrimitiveLayer  = 3;
inline constexpr uint32_t PrimitiveFlags  = 4;
inline constexpr uint32_t PrimitiveCulled = 1u << 0;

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
};

// `position_and_params` is the number of 4-word vertex outputs: position plus
// each parameter. Phase A supports position and parameter outputs only.
inline Layout MakeLayout(uint32_t position_and_params, uint32_t max_vertices,
                         uint32_t max_primitives, uint32_t corners) {
	Layout l {};
	l.vertex_words   = position_and_params * 4u;
	l.max_vertices   = max_vertices;
	l.max_primitives = max_primitives;
	l.corners        = corners != 0u ? corners : 3u;
	l.vertex_base    = HeaderWords;
	l.primitive_base = l.vertex_base + max_vertices * l.vertex_words;
	l.block_words    = l.primitive_base + max_primitives * PrimitiveStride;
	return l;
}

} // namespace Libs::Graphics::MeshFallback

#endif
