#include "graphics/native_backend/meshlet.h"

#include "graphics/native_backend/backend/meshletShaders.h"

#include <array>
#include <utility>

namespace Libs::Graphics::NativeBackend {
namespace {

constexpr uint32_t kSpirVMagic = 0x07230203u;

bool SetReject(MeshletReject* out, MeshletReject reject) noexcept {
	if (out != nullptr) *out = reject;
	return false;
}

MeshletPipelineResult FailPipe(BackendError error, std::string message, VkResult vk = VK_SUCCESS) {
	MeshletPipelineResult result;
	result.ok        = false;
	result.error     = error;
	result.vk_result = vk;
	result.message   = std::move(message);
	return result;
}

bool CreateDispatchComplete(const VulkanDispatch& d) noexcept {
	return d.create_shader_module != nullptr && d.destroy_shader_module != nullptr &&
	       d.create_descriptor_set_layout != nullptr && d.destroy_descriptor_set_layout != nullptr &&
	       d.create_pipeline_layout != nullptr && d.destroy_pipeline_layout != nullptr &&
	       d.create_compute_pipelines != nullptr && d.destroy_pipeline != nullptr;
}

bool OffsetToWords(VkDeviceSize byte_offset, uint32_t& words_out) noexcept {
	if ((byte_offset & 3u) != 0) return false;
	const uint64_t words = byte_offset / sizeof(uint32_t);
	if (words > 0xffffffffull) return false;
	words_out = static_cast<uint32_t>(words);
	return true;
}

bool SourceProven(MeshletCountSource source) noexcept {
	switch (source) {
		case MeshletCountSource::HostVerifiedHeaders:
		case MeshletCountSource::HostKnownLayout:
			return true;
		case MeshletCountSource::Unknown:
		case MeshletCountSource::DeviceHeadersUnverified:
		default:
			return false;
	}
}

// Overflow-free range proof: count elements of `elem_words` each fit in
// [offset, offset+capacity). Division form avoids u32/u64 surprises.
bool RangeFits(uint32_t offset, uint32_t count, uint32_t elem_words, uint32_t capacity) noexcept {
	if (elem_words == 0) return false;
	if (offset > capacity) return false;
	return count <= (capacity - offset) / elem_words;
}

enum class RoleKind : uint8_t { Header, SrcVertex, SrcIndex, DstVertex, DstIndex, Status };

struct RoleRange {
	VkBuffer buffer = VK_NULL_HANDLE;
	uint64_t begin  = 0; // words, relative to the buffer base
	uint64_t end    = 0; // exclusive
	RoleKind kind   = RoleKind::Header;
};

bool PairIdenticalInPlaceOk(const RoleRange& a, const RoleRange& b) noexcept {
	if (!(a.begin == b.begin && a.end == b.end)) return false;
	if (a.kind == RoleKind::SrcVertex && b.kind == RoleKind::DstVertex) return true;
	if (a.kind == RoleKind::DstVertex && b.kind == RoleKind::SrcVertex) return true;
	if (a.kind == RoleKind::SrcIndex && b.kind == RoleKind::DstIndex) return true;
	if (a.kind == RoleKind::DstIndex && b.kind == RoleKind::SrcIndex) return true;
	return false;
}

} // namespace

MeshletReject ValidateMeshletHeaders(const uint32_t* headers, uint32_t meshlet_count,
                                     uint32_t vertex_stride_words, uint32_t corners,
                                     uint32_t src_vertex_capacity_words, uint32_t src_index_capacity_words,
                                     uint32_t dst_vertex_capacity_words, uint32_t dst_index_capacity_words,
                                     MeshletTotals* totals_out, uint32_t* bad_meshlet) noexcept {
	MeshletTotals totals{};
	auto fail = [&](MeshletReject reject, uint32_t m) noexcept {
		if (totals_out != nullptr) *totals_out = totals;
		if (bad_meshlet != nullptr) *bad_meshlet = m;
		return reject;
	};
	if (vertex_stride_words == 0) return fail(MeshletReject::InvalidStride, 0);
	if (corners == 0 || corners > 4) return fail(MeshletReject::InvalidCorners, 0);
	if (meshlet_count != 0 && headers == nullptr) return fail(MeshletReject::InvalidArgument, 0);

	for (uint32_t m = 0; m < meshlet_count; ++m) {
		const uint32_t* h    = headers + uint64_t {m} * kMeshletHeaderWords;
		const uint32_t vc    = h[kMeshletHeaderVertexCount];
		const uint32_t tc    = h[kMeshletHeaderTriangleCount];
		const uint32_t voff  = h[kMeshletHeaderVertexOffset];
		const uint32_t toff  = h[kMeshletHeaderTriangleOffset];
		if (!RangeFits(voff, vc, vertex_stride_words, src_vertex_capacity_words)) {
			return fail(MeshletReject::VertexPayloadOutOfRange, m);
		}
		if (!RangeFits(toff, tc, corners, src_index_capacity_words)) {
			return fail(MeshletReject::IndexPayloadOutOfRange, m);
		}
		const uint64_t need_vw = uint64_t {vc} * vertex_stride_words;
		const uint64_t need_i  = uint64_t {tc} * corners;
		if (totals.dst_vertex_words + need_vw > dst_vertex_capacity_words) {
			return fail(MeshletReject::DstVertexCapacityExceeded, m);
		}
		if (totals.dst_index_words + need_i > dst_index_capacity_words) {
			return fail(MeshletReject::DstIndexCapacityExceeded, m);
		}
		totals.dst_vertex_words += need_vw;
		totals.dst_vertex_elems += vc;
		totals.dst_index_words += need_i;
		const uint64_t vend = uint64_t {voff} + need_vw;
		const uint64_t iend = uint64_t {toff} + need_i;
		if (vend > totals.src_vertex_end) totals.src_vertex_end = vend;
		if (iend > totals.src_index_end) totals.src_index_end = iend;
	}
	if (totals_out != nullptr) *totals_out = totals;
	if (bad_meshlet != nullptr) *bad_meshlet = meshlet_count; // sentinel: none bad
	return MeshletReject::None;
}

MeshletReject ValidateMeshletIndices(const uint32_t* headers, uint32_t meshlet_count, uint32_t corners,
                                     const uint32_t* src_indices, uint32_t src_index_span_words,
                                     uint32_t* bad_meshlet, uint32_t* bad_corner) noexcept {
	auto fail = [&](MeshletReject reject, uint32_t m, uint32_t c) noexcept {
		if (bad_meshlet != nullptr) *bad_meshlet = m;
		if (bad_corner != nullptr) *bad_corner = c;
		return reject;
	};
	if (corners == 0 || corners > 4) return fail(MeshletReject::InvalidCorners, 0, 0);
	if (meshlet_count == 0) return MeshletReject::None;
	if (headers == nullptr || src_indices == nullptr) return fail(MeshletReject::InvalidArgument, 0, 0);

	for (uint32_t m = 0; m < meshlet_count; ++m) {
		const uint32_t* h    = headers + uint64_t {m} * kMeshletHeaderWords;
		const uint32_t vc    = h[kMeshletHeaderVertexCount];
		const uint32_t tc    = h[kMeshletHeaderTriangleCount];
		const uint32_t toff  = h[kMeshletHeaderTriangleOffset];
		if (!RangeFits(toff, tc, corners, src_index_span_words)) {
			return fail(MeshletReject::IndexPayloadOutOfRange, m, 0);
		}
		const uint64_t total = uint64_t {tc} * corners;
		for (uint64_t c = 0; c < total; ++c) {
			if (src_indices[toff + c] >= vc) {
				return fail(MeshletReject::VertexIndexOutOfRange, m, static_cast<uint32_t>(c));
			}
		}
	}
	return MeshletReject::None;
}

MeshletReject ValidateMeshletDesc(const MeshletDesc& desc) noexcept {
	if (desc.vertex_stride_words == 0) return MeshletReject::InvalidStride;
	if (desc.corners == 0 || desc.corners > 4) return MeshletReject::InvalidCorners;
	if (desc.subgroup_size != 0 && desc.subgroup_size != kMeshletRequiredSubgroupSize) {
		return MeshletReject::InvalidSubgroupSize;
	}
	if (!SourceProven(desc.count_source)) return MeshletReject::UnprovenCountSource;
	if (desc.status_capacity_words < 1) return MeshletReject::StatusCapacityExceeded;

	// 4 * meshlet_count must fit the header capacity (and u32).
	if (uint64_t {desc.meshlet_count} * kMeshletHeaderWords > desc.header_capacity_words) {
		return MeshletReject::HeaderCapacityExceeded;
	}

	uint32_t hoff = 0, svoff = 0, sioff = 0, dvoff = 0, dioff = 0, stoff = 0;
	if (!OffsetToWords(desc.header_offset_bytes, hoff) ||
	    !OffsetToWords(desc.src_vertex_offset_bytes, svoff) ||
	    !OffsetToWords(desc.src_index_offset_bytes, sioff) ||
	    !OffsetToWords(desc.dst_vertex_offset_bytes, dvoff) ||
	    !OffsetToWords(desc.dst_index_offset_bytes, dioff) ||
	    !OffsetToWords(desc.status_offset_bytes, stoff)) {
		return MeshletReject::MisalignedOffset;
	}
	// offset + accessed <= u32 word space (shader indexes in u32).
	auto overflow = [](uint32_t off, uint32_t len) noexcept {
		return uint64_t {off} + len > 0xffffffffull;
	};
	if (overflow(hoff, desc.meshlet_count * kMeshletHeaderWords) ||
	    overflow(svoff, desc.src_vertex_capacity_words) ||
	    overflow(sioff, desc.src_index_capacity_words) ||
	    overflow(dvoff, desc.dst_vertex_capacity_words) ||
	    overflow(dioff, desc.dst_index_capacity_words) || overflow(stoff, 1)) {
		return MeshletReject::OffsetOverflow;
	}

	if (desc.header_buffer == VK_NULL_HANDLE || desc.src_vertex_buffer == VK_NULL_HANDLE ||
	    desc.src_index_buffer == VK_NULL_HANDLE || desc.dst_vertex_buffer == VK_NULL_HANDLE ||
	    desc.dst_index_buffer == VK_NULL_HANDLE || desc.status_buffer == VK_NULL_HANDLE) {
		return MeshletReject::NullBuffer;
	}

	// Aliasing. Accessed ranges: headers precisely (4*count), status 1
	// word, payload roles conservatively to their capacities (the desc
	// carries no per-meshlet extents; ValidateMeshletHeaders totals are
	// the integrator's proof, not a record-time range). Same-buffer
	// ranges must be disjoint, except the two identical-range in-place
	// pairs (src<->dst vertices, src<->dst indices) when that buffer
	// serves no other role. Anything else rejected => caller fallback.
	std::array<RoleRange, 6> roles{};
	roles[0] = {desc.header_buffer, hoff, uint64_t {hoff} + uint64_t {desc.meshlet_count} * kMeshletHeaderWords,
	            RoleKind::Header};
	roles[1] = {desc.src_vertex_buffer, svoff, uint64_t {svoff} + desc.src_vertex_capacity_words,
	            RoleKind::SrcVertex};
	roles[2] = {desc.src_index_buffer, sioff, uint64_t {sioff} + desc.src_index_capacity_words, RoleKind::SrcIndex};
	roles[3] = {desc.dst_vertex_buffer, dvoff, uint64_t {dvoff} + desc.dst_vertex_capacity_words,
	            RoleKind::DstVertex};
	roles[4] = {desc.dst_index_buffer, dioff, uint64_t {dioff} + desc.dst_index_capacity_words, RoleKind::DstIndex};
	roles[5] = {desc.status_buffer, stoff, uint64_t {stoff} + 1u, RoleKind::Status};
	for (uint32_t i = 0; i < roles.size(); ++i) {
		for (uint32_t j = i + 1; j < roles.size(); ++j) {
			if (roles[i].buffer != roles[j].buffer) continue;
			if (!(roles[i].begin < roles[j].end && roles[j].begin < roles[i].end)) continue; // disjoint
			if (!PairIdenticalInPlaceOk(roles[i], roles[j])) return MeshletReject::PartialOverlap;
			// Identical in-place pair allowed only if no third role uses
			// this buffer (cross-role clobbering would be possible).
			for (uint32_t k = 0; k < roles.size(); ++k) {
				if (k != i && k != j && roles[k].buffer == roles[i].buffer) {
					return MeshletReject::PartialOverlap;
				}
			}
		}
	}
	return MeshletReject::None;
}

// MESH-VALIDATE: full-payload predicate. Order is deliberate and matches
// the reject enum documentation: geometry args, then argument nullity,
// then header span, then per-meshlet payload/destination bounds, then
// optional host count caps, then primitive-index range. Every check is
// fail-closed and no check can wrap (u64/division forms only).
MeshletReject ValidateMeshletPayload(const MeshletPayloadDesc& desc, MeshletTotals* totals_out,
                                     uint32_t* bad_meshlet, uint32_t* bad_corner) noexcept {
	MeshletTotals totals{};
	auto fail = [&](MeshletReject reject, uint32_t m, uint32_t c) noexcept {
		if (totals_out != nullptr) *totals_out = totals;
		if (bad_meshlet != nullptr) *bad_meshlet = m;
		if (bad_corner != nullptr) *bad_corner = c;
		return reject;
	};
	if (desc.vertex_stride_words == 0) return fail(MeshletReject::InvalidStride, 0, 0);
	if (desc.corners == 0 || desc.corners > 4) return fail(MeshletReject::InvalidCorners, 0, 0);
	if (desc.meshlet_count == 0) return fail(MeshletReject::None, 0, 0);
	// The decode reads all three spans; null is never "empty" here.
	if (desc.headers == nullptr || desc.src_vertices == nullptr || desc.src_indices == nullptr) {
		return fail(MeshletReject::InvalidArgument, 0, 0);
	}
	// Header span: 4 words per meshlet, checked in 64-bit so a huge count
	// cannot wrap u32 (and is rejected before any header dereference).
	if (uint64_t {desc.meshlet_count} * kMeshletHeaderWords > desc.header_capacity_words) {
		return fail(MeshletReject::HeaderCapacityExceeded, 0, 0);
	}
	uint32_t    bad    = 0;
	MeshletReject reject = ValidateMeshletHeaders(
	    desc.headers, desc.meshlet_count, desc.vertex_stride_words, desc.corners,
	    desc.src_vertex_capacity_words, desc.src_index_capacity_words,
	    desc.dst_vertex_capacity_words, desc.dst_index_capacity_words, &totals, &bad);
	if (reject != MeshletReject::None) return fail(reject, bad, 0);
	// Optional host policy caps (0 = uncapped), per meshlet.
	if (desc.max_vertices_per_meshlet != 0 || desc.max_triangles_per_meshlet != 0) {
		for (uint32_t m = 0; m < desc.meshlet_count; ++m) {
			const uint32_t* h  = desc.headers + uint64_t {m} * kMeshletHeaderWords;
			const uint32_t  vc = h[kMeshletHeaderVertexCount];
			const uint32_t  tc = h[kMeshletHeaderTriangleCount];
			if ((desc.max_vertices_per_meshlet != 0 && vc > desc.max_vertices_per_meshlet) ||
			    (desc.max_triangles_per_meshlet != 0 && tc > desc.max_triangles_per_meshlet)) {
				return fail(MeshletReject::MeshletCountExceeded, m, 0);
			}
		}
	}
	// Primitive indices must reference a valid local vertex, and every read
	// must be inside the index span (same bound the decode uses).
	uint32_t bm = 0, bc = 0;
	reject = ValidateMeshletIndices(desc.headers, desc.meshlet_count, desc.corners, desc.src_indices,
	                                desc.src_index_capacity_words, &bm, &bc);
	if (reject != MeshletReject::None) return fail(reject, bm, bc);
	return fail(MeshletReject::None, desc.meshlet_count, 0); // sentinel: none bad
}

MeshletPipelineResult CreateMeshletPipeline(VkDevice device, const VulkanDispatch& dispatch,
                                            uint32_t subgroup_size, VkPipelineCache pipeline_cache) {
	if (device == VK_NULL_HANDLE) {
		return FailPipe(BackendError::InvalidArgument, "CreateMeshletPipeline: null VkDevice");
	}
	if (subgroup_size != kMeshletRequiredSubgroupSize) {
		return FailPipe(BackendError::InvalidArgument,
		                "CreateMeshletPipeline: subgroup size must be 64 (Polaris/GFX8 wave64)");
	}
	const std::span<const uint32_t> spirv(kMeshletSpirV, kMeshletSpirVCount);
	if (spirv.size() < 5 || spirv[0] != kSpirVMagic) {
		return FailPipe(BackendError::InvalidSpirV, "CreateMeshletPipeline: embedded SPIR-V has bad header");
	}
	if (!CreateDispatchComplete(dispatch)) {
		return FailPipe(BackendError::MissingDispatch, "CreateMeshletPipeline: incomplete Vulkan create dispatch");
	}

	MeshletPipeline created;
	created.subgroup_size = subgroup_size;

	std::array<VkDescriptorSetLayoutBinding, 6> bindings{};
	for (uint32_t i = 0; i < 6; ++i) {
		bindings[i].binding         = i;
		bindings[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[i].descriptorCount = 1;
		bindings[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
	}
	VkDescriptorSetLayoutCreateInfo set_info{};
	set_info.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	set_info.bindingCount = static_cast<uint32_t>(bindings.size());
	set_info.pBindings    = bindings.data();
	VkResult result = dispatch.create_descriptor_set_layout(device, &set_info, nullptr, &created.set_layout);
	if (result != VK_SUCCESS) {
		return FailPipe(BackendError::VulkanFailure, "CreateMeshletPipeline: vkCreateDescriptorSetLayout failed",
		                result);
	}

	VkPushConstantRange push_range{};
	push_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	push_range.offset     = 0;
	push_range.size       = kMeshletPushConstantSize;
	VkPipelineLayoutCreateInfo layout_info{};
	layout_info.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layout_info.setLayoutCount         = 1;
	layout_info.pSetLayouts            = &created.set_layout;
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges    = &push_range;
	result = dispatch.create_pipeline_layout(device, &layout_info, nullptr, &created.layout);
	if (result != VK_SUCCESS) {
		DestroyMeshletPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateMeshletPipeline: vkCreatePipelineLayout failed", result);
	}

	VkShaderModule module = VK_NULL_HANDLE;
	VkShaderModuleCreateInfo module_info{};
	module_info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	module_info.codeSize = spirv.size() * sizeof(uint32_t);
	module_info.pCode    = spirv.data();
	result               = dispatch.create_shader_module(device, &module_info, nullptr, &module);
	if (result != VK_SUCCESS) {
		if (module != VK_NULL_HANDLE) dispatch.destroy_shader_module(device, module, nullptr);
		DestroyMeshletPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateMeshletPipeline: vkCreateShaderModule failed", result);
	}

	VkPipelineShaderStageCreateInfo stage{};
	stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
	stage.module = module;
	stage.pName  = "main";
	VkComputePipelineCreateInfo pipeline_info{};
	pipeline_info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	pipeline_info.stage = stage;
	pipeline_info.layout = created.layout;
	result               = dispatch.create_compute_pipelines(device, pipeline_cache, 1, &pipeline_info, nullptr,
	                                                         &created.pipeline);
	dispatch.destroy_shader_module(device, module, nullptr);
	if (result != VK_SUCCESS) {
		DestroyMeshletPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateMeshletPipeline: vkCreateComputePipelines failed", result);
	}

	MeshletPipelineResult out;
	out.ok    = true;
	out.value = created;
	return out;
}

void DestroyMeshletPipeline(VkDevice device, const VulkanDispatch& dispatch, MeshletPipeline& pipeline) noexcept {
	if (device == VK_NULL_HANDLE || !CreateDispatchComplete(dispatch)) {
		pipeline = {};
		return;
	}
	if (pipeline.pipeline != VK_NULL_HANDLE) dispatch.destroy_pipeline(device, pipeline.pipeline, nullptr);
	if (pipeline.layout != VK_NULL_HANDLE) dispatch.destroy_pipeline_layout(device, pipeline.layout, nullptr);
	if (pipeline.set_layout != VK_NULL_HANDLE) {
		dispatch.destroy_descriptor_set_layout(device, pipeline.set_layout, nullptr);
	}
	pipeline = {};
}

bool RecordMeshletDecode(VkCommandBuffer cmd, const VulkanDispatch& dispatch, const MeshletPipeline& pipeline,
                         VkDescriptorSet set, const MeshletDesc& desc, MeshletReject* reject_out) noexcept {
	if (cmd == VK_NULL_HANDLE || set == VK_NULL_HANDLE || !pipeline.valid()) {
		return SetReject(reject_out, MeshletReject::InvalidArgument);
	}
	const MeshletReject validation = ValidateMeshletDesc(desc);
	if (validation != MeshletReject::None) return SetReject(reject_out, validation);

	if (desc.meshlet_count == 0) {
		if (reject_out != nullptr) *reject_out = MeshletReject::None;
		return true;
	}

	if (dispatch.cmd_bind_pipeline == nullptr || dispatch.cmd_bind_descriptor_sets == nullptr ||
	    dispatch.cmd_push_constants == nullptr || dispatch.cmd_dispatch == nullptr ||
	    (desc.barrier_before && dispatch.cmd_pipeline_barrier == nullptr)) {
		return SetReject(reject_out, MeshletReject::InvalidArgument);
	}

	uint32_t hoff = 0, svoff = 0, sioff = 0, dvoff = 0, dioff = 0, stoff = 0;
	OffsetToWords(desc.header_offset_bytes, hoff);
	OffsetToWords(desc.src_vertex_offset_bytes, svoff);
	OffsetToWords(desc.src_index_offset_bytes, sioff);
	OffsetToWords(desc.dst_vertex_offset_bytes, dvoff);
	OffsetToWords(desc.dst_index_offset_bytes, dioff);
	OffsetToWords(desc.status_offset_bytes, stoff);

	if (desc.barrier_before) {
		std::array<VkBufferMemoryBarrier, 6> barriers{};
		uint32_t barrier_count = 0;
		auto add_barrier = [&](VkBuffer buffer) {
			for (uint32_t i = 0; i < barrier_count; ++i) {
				if (barriers[i].buffer == buffer) return; // deduplicate aliased roles
			}
			VkBufferMemoryBarrier& barrier = barriers[barrier_count++];
			barrier.sType                  = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
			barrier.srcAccessMask          = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.dstAccessMask          = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
			barrier.srcQueueFamilyIndex    = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex    = VK_QUEUE_FAMILY_IGNORED;
			barrier.buffer                 = buffer;
			barrier.offset                 = 0;
			barrier.size                   = VK_WHOLE_SIZE;
		};
		add_barrier(desc.header_buffer);
		add_barrier(desc.src_vertex_buffer);
		add_barrier(desc.src_index_buffer);
		add_barrier(desc.dst_vertex_buffer);
		add_barrier(desc.dst_index_buffer);
		add_barrier(desc.status_buffer);
		dispatch.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, barrier_count, barriers.data(),
		                              0, nullptr);
	}

	dispatch.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
	dispatch.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.layout, 0, 1, &set, 0, nullptr);
	const MeshletPushConstants push{desc.meshlet_count,
	                                desc.corners,
	                                desc.vertex_stride_words,
	                                hoff,
	                                svoff,
	                                sioff,
	                                dvoff,
	                                dioff,
	                                stoff,
	                                desc.header_capacity_words,
	                                desc.src_vertex_capacity_words,
	                                desc.src_index_capacity_words,
	                                desc.dst_vertex_capacity_words,
	                                desc.dst_index_capacity_words,
	                                desc.status_capacity_words,
	                                0};
	dispatch.cmd_push_constants(cmd, pipeline.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
	                            static_cast<uint32_t>(sizeof(push)), &push);
	dispatch.cmd_dispatch(cmd, 1, 1, 1);
	if (reject_out != nullptr) *reject_out = MeshletReject::None;
	return true;
}

const char* MeshletRejectName(MeshletReject reject) noexcept {
	switch (reject) {
		case MeshletReject::None: return "none";
		case MeshletReject::InvalidArgument: return "invalid-argument";
		case MeshletReject::NullBuffer: return "null-buffer";
		case MeshletReject::MisalignedOffset: return "misaligned-offset";
		case MeshletReject::InvalidSubgroupSize: return "invalid-subgroup-size";
		case MeshletReject::InvalidStride: return "invalid-stride";
		case MeshletReject::InvalidCorners: return "invalid-corners";
		case MeshletReject::UnprovenCountSource: return "unproven-count-source";
		case MeshletReject::HeaderCapacityExceeded: return "header-capacity-exceeded";
		case MeshletReject::HeaderOutOfRange: return "header-out-of-range";
		case MeshletReject::MeshletCountExceeded: return "meshlet-count-exceeded";
		case MeshletReject::VertexPayloadOutOfRange: return "vertex-payload-out-of-range";
		case MeshletReject::IndexPayloadOutOfRange: return "index-payload-out-of-range";
		case MeshletReject::VertexIndexOutOfRange: return "vertex-index-out-of-range";
		case MeshletReject::DstVertexCapacityExceeded: return "dst-vertex-capacity-exceeded";
		case MeshletReject::DstIndexCapacityExceeded: return "dst-index-capacity-exceeded";
		case MeshletReject::StatusCapacityExceeded: return "status-capacity-exceeded";
		case MeshletReject::OffsetOverflow: return "offset-overflow";
		case MeshletReject::PartialOverlap: return "partial-overlap";
	}
	return "unknown";
}

bool MeshletSerialReference(const MeshletHostInputs& in) noexcept {
	if (in.meshlet_count == 0) {
		// Empty decode is a no-op, provided geometry args are sane.
		return in.vertex_stride_words != 0 && in.corners >= 1 && in.corners <= 4;
	}
	if (in.headers == nullptr || in.src_vertices == nullptr || in.src_indices == nullptr ||
	    in.dst_vertices == nullptr || in.dst_indices == nullptr) {
		return false;
	}
	if (ValidateMeshletHeaders(in.headers, in.meshlet_count, in.vertex_stride_words, in.corners,
	                           in.src_vertex_words, in.src_index_words, in.dst_vertex_words,
	                           in.dst_index_words) != MeshletReject::None) {
		return false;
	}
	if (ValidateMeshletIndices(in.headers, in.meshlet_count, in.corners, in.src_indices,
	                           in.src_index_words) != MeshletReject::None) {
		return false;
	}
	uint64_t dst_vw = 0, dst_elems = 0, dst_i = 0;
	for (uint32_t m = 0; m < in.meshlet_count; ++m) {
		const uint32_t* h = in.headers + uint64_t {m} * kMeshletHeaderWords;
		const uint32_t vc = h[kMeshletHeaderVertexCount];
		const uint32_t tc = h[kMeshletHeaderTriangleCount];
		const uint32_t vo = h[kMeshletHeaderVertexOffset];
		const uint32_t to = h[kMeshletHeaderTriangleOffset];
		const uint64_t vw = uint64_t {vc} * in.vertex_stride_words;
		for (uint64_t w = 0; w < vw; ++w) in.dst_vertices[dst_vw + w] = in.src_vertices[vo + w];
		const uint64_t corners_total = uint64_t {tc} * in.corners;
		for (uint64_t c = 0; c < corners_total; ++c) {
			in.dst_indices[dst_i + c] = static_cast<uint32_t>(dst_elems + in.src_indices[to + c]);
		}
		dst_vw += vw;
		dst_elems += vc;
		dst_i += corners_total;
	}
	return true;
}

bool MeshletHostModel(const MeshletHostInputs& in) noexcept {
	if (in.vertex_stride_words == 0 || in.corners == 0 || in.corners > 4) return false;
	if (in.meshlet_count == 0) return true;
	if (in.headers == nullptr || in.src_vertices == nullptr || in.src_indices == nullptr ||
	    in.dst_vertices == nullptr || in.dst_indices == nullptr) {
		return false;
	}
	// Mirror of meshlet.comp: one wave64 looping meshlets; LDS header
	// staging; lane-strided vertex copy; 64-corner LDS index tiles with
	// a snapshot before any store; invalid items skipped (status set),
	// destination bases advance only for valid meshlets.
	uint64_t dst_vw_pos = 0, dst_elems_pos = 0, dst_i_pos = 0;
	bool bad = false;
	for (uint32_t m = 0; m < in.meshlet_count; ++m) {
		std::array<uint32_t, kMeshletHeaderWords> s_header{};
		for (uint32_t i = 0; i < kMeshletHeaderWords; ++i) {
			s_header[i] = in.headers[uint64_t {m} * kMeshletHeaderWords + i];
		}
		const uint32_t vc = s_header[kMeshletHeaderVertexCount];
		const uint32_t tc = s_header[kMeshletHeaderTriangleCount];
		const uint32_t vo = s_header[kMeshletHeaderVertexOffset];
		const uint32_t to = s_header[kMeshletHeaderTriangleOffset];
		bool valid = RangeFits(vo, vc, in.vertex_stride_words, in.src_vertex_words) &&
		             RangeFits(to, tc, in.corners, in.src_index_words);
		const uint64_t need_vw = uint64_t {vc} * in.vertex_stride_words;
		const uint64_t need_i  = uint64_t {tc} * in.corners;
		if (valid && (dst_vw_pos + need_vw > in.dst_vertex_words || dst_i_pos + need_i > in.dst_index_words)) {
			valid = false;
		}
		if (!valid) {
			bad = true;
			continue;
		}
		// Vertex copy (lane-strided order is unobservable in the result).
		for (uint64_t w = 0; w < need_vw; ++w) {
			in.dst_vertices[dst_vw_pos + w] = in.src_vertices[vo + w];
		}
		// Index decode in 64-corner LDS tiles.
		for (uint64_t base = 0; base < need_i; base += kMeshletWorkgroupSize) {
			std::array<uint32_t, kMeshletWorkgroupSize> s_tile{};
			for (uint32_t lane = 0; lane < kMeshletWorkgroupSize; ++lane) {
				const uint64_t c = base + lane;
				s_tile[lane] = c < need_i ? in.src_indices[to + c] : 0u;
			}
			for (uint32_t lane = 0; lane < kMeshletWorkgroupSize; ++lane) {
				const uint64_t c = base + lane;
				if (c >= need_i) continue;
				const uint32_t v = s_tile[lane];
				if (v >= vc) {
					bad = true; // shader: atomicAdd(s_bad_total,1), no store
				} else {
					in.dst_indices[dst_i_pos + c] = static_cast<uint32_t>(dst_elems_pos + v);
				}
			}
		}
		dst_vw_pos += need_vw;
		dst_elems_pos += vc;
		dst_i_pos += need_i;
	}
	return !bad;
}

} // namespace Libs::Graphics::NativeBackend
