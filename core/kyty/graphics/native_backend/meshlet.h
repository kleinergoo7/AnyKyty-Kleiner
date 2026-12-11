#pragma once

// L3-C4: native meshlet decode compute module (master plan §15.1 Stage 3,
// "meshlet decode in compute, fed by Stage 1/2 outputs directly in device
// memory"). Full audit + contract: docs/dev/experimental/l3/MESHLET.md.
//
// What this module is (and is not): it decodes an explicit meshlet
// PAYLOAD into device-resident vertex/index buffers in one compute
// dispatch. It does NOT replace the guest mesh shader body: the probed
// guest mesh programs (seed-base-10) are full vertex-transform/cull
// programs reading SRT descriptors directly (see MESHLET.md §2), with
// no proven meshlet-header payload format. This module is the native
// pipeline's decode primitive for payloads in the format below (the
// format the §15 Stage-1/2 native pipeline produces); the existing
// guest mesh-as-compute path stays the fallback for guest mesh draws
// until a capture proves a guest payload matches this format.
//
// Payload format (all words u32, std430):
//   headers[m]   = {vertex_count, triangle_count,
//                   vertex_offset_words, triangle_offset_words}
//                   4 words per meshlet, in the headers buffer.
//   src vertices = vertex_count * vertex_stride_words opaque words per
//                   meshlet at vertex_offset_words (stride is a
//                   host-proven push constant, >= 1).
//   src indices  = triangle_count * corners u32 indices per meshlet at
//                   triangle_offset_words (corners is a host-proven
//                   push constant, 1..4; 3 = triangles). Each index is
//                   relative to its meshlet's vertex base and must be
//                   < that meshlet's vertex_count.
// Output: destination vertices are the meshlet vertex blocks copied
// verbatim in meshlet order; destination indices are REBASED by the
// cumulative destination vertex-element base. No transform, no cull,
// no value substitution of any kind.
//
// Algorithm (Polaris/GFX8, wave64, no global scratch beyond the output
// buffers and one status word): exactly ONE workgroup of 64 lanes is
// dispatched and loops over meshlets. Per meshlet lane 0 stages the
// header in LDS; all lanes copy vertex words lane-strided; indices are
// decoded in 64-corner LDS tiles (snapshot -> barrier -> rebase/store
// -> barrier). Destination bases are running register counters, so no
// pre-scan or scratch buffer is needed; single-workgroup sequencing
// also makes identical-range in-place aliasing safe (disjoint, ordered
// elements). The trade is meshlet-level serialisation (depth
// O(meshlets * (verts+tris)/64)) for correctness without scratch --
// the same deliberate trade as prefixScan.h. A multi-workgroup form
// would need a host-computed layout buffer / cross-workgroup scan.
// LDS use: 4-word header + 64-word tile + 2 scalars = 276 bytes.
//
// Verified bounds (master-plan Amendment 3; invalid => false, NEVER
// clamp): RecordMeshletDecode validates everything host-provable
// before recording anything, and returns false -- recording nothing --
// unless ALL of the following hold:
//   * subgroup size exactly 64 (Polaris/GFX8 wave64);
//   * every buffer non-null, every byte offset 4-byte aligned, every
//     offset+capacity inside u32 word space, status capacity >= 1;
//   * vertex_stride_words >= 1 and 1 <= corners <= 4;
//   * the meshlet headers/indices are HOST-PROVEN for this dispatch
//     (MeshletCountSource::HostVerifiedHeaders / HostKnownLayout):
//     the integrator ran ValidateMeshletHeaders + ValidateMeshletIndices
//     over a host mirror of the payload (or a host-known layout) and
//     both passed. DeviceHeadersUnverified / Unknown are unproven:
//     recording returns false and the caller falls back (existing
//     guest mesh-as-compute path). num_records-style descriptor counts
//     are capacities, never the meshlet count, unless equality was
//     captured -- the integrator owns that proof, as in prefixScan.
//   * header_capacity_words >= 4 * meshlet_count (overflow-checked);
//   * no partial same-buffer overlap between accessed ranges
//     (identical ranges and disjoint ranges are allowed; see .cpp).
// ValidateMeshletHeaders additionally proves, per meshlet, that the
// source vertex/index ranges and the cumulative destination ranges
// fit the capacities derived from REAL buffer byte sizes, and
// ValidateMeshletIndices proves every index < its meshlet's
// vertex_count. meshlet_count==0 (proven) records nothing, returns
// true (an empty decode is a no-op).
//
// Defence in depth (unreachable in the proven path): meshlet.comp
// re-checks every header/index against the pushed capacities. An
// invalid meshlet/corner stores NOTHING for that item (never a clamped
// or substituted value) and lane 0 sets status_words[status_offset]=1.
// If the integrator ever observes status==1 after a recorded dispatch,
// the payload raced its host validation: discard the outputs and fall
// back; do not draw from them. The status word is integrator-owned
// (zero it before the dispatch if shadow-checking).
//
// Descriptor contract (same discipline as prefixScan.h/argsGen.h): the
// integrator builds descriptor set 0 with bindings 0..5 covering each
// buffer from byte offset 0 (VK_WHOLE_SIZE or full size); subrange
// selection is by the push-constant word offsets, the single source of
// truth here. Capacities in MeshletDesc are WORDS available from the
// respective offset to the end of the real host buffer, derived by the
// integrator from real buffer byte sizes -- never from descriptor
// num_records unless stride-4 equality was captured.

#include "graphics/native_backend/backend/vulkanBackend.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace Libs::Graphics::NativeBackend {

inline constexpr uint32_t kMeshletHeaderWords       = 4;
inline constexpr uint32_t kMeshletWorkgroupSize     = 64;
inline constexpr uint32_t kMeshletRequiredSubgroupSize = 64;
inline constexpr uint32_t kMeshletPushConstantSize  = 64;
// LDS: header (4w) + valid/bad scalars (2w) + one 64-word index tile.
inline constexpr uint32_t kMeshletLdsBytes = (4u + 2u + 64u) * sizeof(uint32_t);
// Header word indices.
inline constexpr uint32_t kMeshletHeaderVertexCount   = 0;
inline constexpr uint32_t kMeshletHeaderTriangleCount = 1;
inline constexpr uint32_t kMeshletHeaderVertexOffset  = 2; // words into src vertex payload
inline constexpr uint32_t kMeshletHeaderTriangleOffset = 3; // indices into src index payload

enum class MeshletCountSource : uint8_t {
	Unknown = 0,
	// Device-resident headers/indices never host-validated for this dispatch.
	DeviceHeadersUnverified,
	// Integrator ran ValidateMeshletHeaders + ValidateMeshletIndices over a
	// host mirror of this exact payload and both passed.
	HostVerifiedHeaders,
	// Payload layout is host-known by construction (e.g. produced by the
	// native Stage-1/2 pipeline into broker-owned buffers with proven
	// counts). Proven if within capacities.
	HostKnownLayout,
};

enum class MeshletReject : uint8_t {
	None = 0,
	InvalidArgument,          // bad stride/corners/subgroup combos, null spans
	NullBuffer,
	MisalignedOffset,         // byte offset not 4-byte aligned
	InvalidSubgroupSize,
	InvalidStride,
	InvalidCorners,
	UnprovenCountSource,      // headers not host-proven (Amendment 3)
	HeaderCapacityExceeded,   // 4*meshlet_count > header capacity / overflow
	HeaderOutOfRange,         // a meshlet's header words exceed the span
	MeshletCountExceeded,     // a meshlet's vertex/triangle count exceeds the host cap
	VertexPayloadOutOfRange,  // vertex_offset + count*stride exceeds src capacity
	IndexPayloadOutOfRange,   // triangle_offset + tris*corners exceeds src capacity
	VertexIndexOutOfRange,    // an index >= its meshlet's vertex_count
	DstVertexCapacityExceeded,
	DstIndexCapacityExceeded,
	StatusCapacityExceeded,
	OffsetOverflow,           // offset + capacity outside u32 word space
	PartialOverlap,           // same VkBuffer, accessed ranges partially overlap
};

struct MeshletDesc {
	VkBuffer             header_buffer          = VK_NULL_HANDLE; // binding 0 (RO)
	VkDeviceSize         header_offset_bytes    = 0;
	uint32_t             header_capacity_words  = 0; // words from header_offset to buffer end
	VkBuffer             src_vertex_buffer      = VK_NULL_HANDLE; // binding 1 (RO)
	VkDeviceSize         src_vertex_offset_bytes = 0;
	uint32_t             src_vertex_capacity_words = 0;
	VkBuffer             src_index_buffer       = VK_NULL_HANDLE; // binding 2 (RO)
	VkDeviceSize         src_index_offset_bytes = 0;
	uint32_t             src_index_capacity_words = 0;
	VkBuffer             dst_vertex_buffer      = VK_NULL_HANDLE; // binding 3
	VkDeviceSize         dst_vertex_offset_bytes = 0;
	uint32_t             dst_vertex_capacity_words = 0;
	VkBuffer             dst_index_buffer       = VK_NULL_HANDLE; // binding 4
	VkDeviceSize         dst_index_offset_bytes = 0;
	uint32_t             dst_index_capacity_words = 0;
	VkBuffer             status_buffer          = VK_NULL_HANDLE; // binding 5 (1 word)
	VkDeviceSize         status_offset_bytes    = 0;
	uint32_t             status_capacity_words  = 0; // >= 1 required
	uint32_t             meshlet_count          = 0;
	uint32_t             vertex_stride_words    = 0; // >= 1
	uint32_t             corners                = 3; // 1..4
	MeshletCountSource   count_source           = MeshletCountSource::Unknown;
	uint32_t             subgroup_size          = 0; // 0 = pipeline's (gated to 64)
	bool                 barrier_before         = true;
};

struct MeshletPushConstants {
	uint32_t meshlet_count               = 0;
	uint32_t corners                     = 0;
	uint32_t vertex_stride_words         = 0;
	uint32_t header_offset_words         = 0;
	uint32_t src_vertex_offset_words     = 0;
	uint32_t src_index_offset_words      = 0;
	uint32_t dst_vertex_offset_words     = 0;
	uint32_t dst_index_offset_words      = 0;
	uint32_t status_offset_words         = 0;
	uint32_t header_capacity_words       = 0;
	uint32_t src_vertex_capacity_words   = 0;
	uint32_t src_index_capacity_words    = 0;
	uint32_t dst_vertex_capacity_words   = 0;
	uint32_t dst_index_capacity_words    = 0;
	uint32_t status_capacity_words       = 0;
	uint32_t reserved0                   = 0;
};
static_assert(sizeof(MeshletPushConstants) == kMeshletPushConstantSize);

// Cumulative destination sizes implied by a header span (64-bit, so the
// overflow check is exact). bad_meshlet is set on rejection.
struct MeshletTotals {
	uint64_t dst_vertex_words   = 0; // sum(vertex_count * stride)
	uint64_t dst_vertex_elems   = 0; // sum(vertex_count)
	uint64_t dst_index_words    = 0; // sum(triangle_count * corners)
	uint64_t src_vertex_end     = 0; // max(vertex_offset + count*stride)
	uint64_t src_index_end      = 0; // max(tri_offset + tris*corners)
};

// Proves per-meshlet header bounds against capacities (words from the
// payload bases). headers is the host mirror, meshlet_count*4 words.
// Returns None iff every meshlet's src ranges fit and the cumulative
// dst ranges fit; on rejection *bad_meshlet (if non-null) is the first
// offending meshlet and *totals_out (if non-null) is partial/zeroed.
[[nodiscard]] MeshletReject ValidateMeshletHeaders(const uint32_t* headers, uint32_t meshlet_count,
                                                   uint32_t vertex_stride_words, uint32_t corners,
                                                   uint32_t src_vertex_capacity_words,
                                                   uint32_t src_index_capacity_words,
                                                   uint32_t dst_vertex_capacity_words,
                                                   uint32_t dst_index_capacity_words,
                                                   MeshletTotals* totals_out = nullptr,
                                                   uint32_t* bad_meshlet = nullptr) noexcept;

// Proves every index in the host mirror is < its meshlet's vertex_count
// and inside the index span. src_indices is measured from the payload
// index base, length src_index_span_words. Headers are assumed to have
// passed ValidateMeshletHeaders (re-checked cheaply where needed:
// a header whose range exceeds the span is IndexPayloadOutOfRange).
[[nodiscard]] MeshletReject ValidateMeshletIndices(const uint32_t* headers, uint32_t meshlet_count,
                                                   uint32_t corners, const uint32_t* src_indices,
                                                   uint32_t src_index_span_words,
                                                   uint32_t* bad_meshlet = nullptr,
                                                   uint32_t* bad_corner = nullptr) noexcept;

// Structural proof for recording (buffers/alignment/source/capacities/
// overlap). Does NOT inspect device payload contents -- the integrator
// must have run the two validators above over a host mirror (or hold a
// HostKnownLayout proof) for the same payload. Returns None iff proven.
[[nodiscard]] MeshletReject ValidateMeshletDesc(const MeshletDesc& desc) noexcept;

// MESH-VALIDATE: full-payload decode validation predicate over a host
// mirror (no Vulkan). Mirrors the meshoptimizer meshlet decoder's
// validate-while-walking discipline (meshoptimizer rev c7d40a18,
// src/meshletcodec.cpp:324-376 decodeVertices/decodeTriangles pointer
// checks, :981-1013 public entry pre-validation): every offset+count
// arithmetic is overflow-free, every read is inside its declared span,
// and the structure is proven before any decode writes. Fail-closed:
// returns the first MeshletReject; None only when the whole payload is
// safe to decode. On rejection *bad_meshlet / *bad_corner (if non-null)
// locate the first offending item; on success *bad_meshlet is the
// meshlet_count sentinel (as in ValidateMeshletHeaders).
struct MeshletPayloadDesc {
	const uint32_t* headers                   = nullptr; // meshlet_count*4 words
	uint32_t        header_capacity_words     = 0;       // real span from headers
	uint32_t        meshlet_count            = 0;
	const uint32_t* src_vertices             = nullptr;
	uint32_t        src_vertex_capacity_words = 0;
	const uint32_t* src_indices              = nullptr;
	uint32_t        src_index_capacity_words  = 0;
	uint32_t        dst_vertex_capacity_words = 0;
	uint32_t        dst_index_capacity_words  = 0;
	uint32_t        vertex_stride_words       = 0;
	uint32_t        corners                  = 3;
	// Optional host policy caps, enforced per meshlet; 0 = uncapped.
	uint32_t        max_vertices_per_meshlet  = 0;
	uint32_t        max_triangles_per_meshlet = 0;
};

[[nodiscard]] MeshletReject ValidateMeshletPayload(const MeshletPayloadDesc& desc,
                                                   MeshletTotals* totals_out = nullptr,
                                                   uint32_t* bad_meshlet = nullptr,
                                                   uint32_t* bad_corner = nullptr) noexcept;

struct MeshletPipeline {
	VkDescriptorSetLayout set_layout    = VK_NULL_HANDLE;
	VkPipelineLayout      layout        = VK_NULL_HANDLE;
	VkPipeline            pipeline      = VK_NULL_HANDLE;
	uint32_t              subgroup_size = 0;
	[[nodiscard]] bool valid() const noexcept {
		return set_layout != VK_NULL_HANDLE && layout != VK_NULL_HANDLE && pipeline != VK_NULL_HANDLE &&
		       subgroup_size == kMeshletRequiredSubgroupSize;
	}
};

struct MeshletPipelineResult {
	bool                 ok       = false;
	MeshletPipeline      value{};
	BackendError         error    = BackendError::Ok;
	VkResult             vk_result = VK_SUCCESS;
	std::string          message;
	[[nodiscard]] explicit operator bool() const noexcept { return ok; }
};

// Creates the standalone decode pipeline (own layout: set0 bindings
// 0..5, one 64-byte COMPUTE push range) from the embedded meshlet
// SPIR-V via the injected dispatch table, mirroring
// CreatePrefixScanPipeline. Fails (creating nothing) unless
// subgroup_size == 64.
[[nodiscard]] MeshletPipelineResult CreateMeshletPipeline(VkDevice device, const VulkanDispatch& dispatch,
                                                          uint32_t subgroup_size,
                                                          VkPipelineCache pipeline_cache = VK_NULL_HANDLE);
void DestroyMeshletPipeline(VkDevice device, const VulkanDispatch& dispatch,
                            MeshletPipeline& pipeline) noexcept;

// Minimal record function. Validates EVERYTHING host-provable before
// recording anything; on any failure returns false, stores the reason
// in *reject_out when non-null, records nothing, and the caller must
// fall back (never a clamped decode). On success records
// [pre-barrier] bind pipeline, bind set 0, push constants,
// dispatch(1,1,1) and returns true. meshlet_count==0 (proven) records
// nothing and returns true. The caller owns the post-dispatch barrier
// to the draw consumer, exactly as with any compute dispatch.
[[nodiscard]] bool RecordMeshletDecode(VkCommandBuffer cmd, const VulkanDispatch& dispatch,
                                       const MeshletPipeline& pipeline, VkDescriptorSet set,
                                       const MeshletDesc& desc, MeshletReject* reject_out = nullptr) noexcept;

[[nodiscard]] const char* MeshletRejectName(MeshletReject reject) noexcept;

// Host-side models (no Vulkan), used by the offline differential test
// and available to the integrator for shadow checks. Spans are measured
// from the payload bases (offsets are 0 here; the desc/push offsets are
// integrator addressing, not payload semantics).
struct MeshletHostInputs {
	const uint32_t* headers       = nullptr; // meshlet_count*4 words
	uint32_t        meshlet_count = 0;
	const uint32_t* src_vertices  = nullptr;
	uint32_t        src_vertex_words = 0; // span length from payload base
	const uint32_t* src_indices   = nullptr;
	uint32_t        src_index_words = 0;
	uint32_t*       dst_vertices  = nullptr;
	uint32_t        dst_vertex_words = 0;
	uint32_t*       dst_indices   = nullptr;
	uint32_t        dst_index_words = 0;
	uint32_t        vertex_stride_words = 0;
	uint32_t        corners       = 3;
};

// Serial reference (payload semantics): validates the WHOLE payload
// first; on any invalid header/index returns false writing NOTHING.
// On success writes the rebased vertex/index outputs and returns true.
[[nodiscard]] bool MeshletSerialReference(const MeshletHostInputs& in) noexcept;

// GPU mirror: single-wave64 loop, LDS header staging, lane-strided
// vertex copy, 64-corner LDS index tiles, per-item skip + status on
// invalid (partial writes ARE possible on invalid input -- the GPU
// cannot roll back; the proven path never reaches it). Returns true
// iff no invalid meshlet/corner was encountered. On valid inputs the
// outputs are identical to MeshletSerialReference.
[[nodiscard]] bool MeshletHostModel(const MeshletHostInputs& in) noexcept;

} // namespace Libs::Graphics::NativeBackend
