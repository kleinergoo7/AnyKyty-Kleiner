#include "graphics/host_gpu/renderer/commandRecorder.h"

#include "common/frameProfile.h"
#include "graphics/host_gpu/renderer/frameGpuTimer.h"

#include <algorithm>
#include <cstdlib>
#include <immintrin.h>
#include <mutex>
#include <unordered_map>

namespace Libs::Graphics {

CommandStream::Chunk::Chunk(size_t capacity): capacity(capacity), arrays(capacity) {
	data = static_cast<std::byte*>(::operator new(capacity, std::align_val_t {Alignment}));
}

CommandStream::Chunk::~Chunk() {
	::operator delete(data, std::align_val_t {Alignment});
}

void CommandStream::NextChunk(size_t bytes) {
	// LIFETIME-FIX5 MINOR-4: obtain/reset the new chunk FIRST, while the
	// previous chunk is still unpublished and m_current still names it --
	// an allocation throw here leaves m_current/m_chunks coherent (the
	// caller may retry or keep recording into the previous chunk), where
	// the old publish-then-allocate order left m_current dangling at the
	// already-published chunk. Recycled chunks are reset at allocation
	// exactly as before (used=0, arrays=capacity below), and obtaining
	// one (TakeRecycled / m_free pop) is unchanged; the only reorder is
	// that all of it now precedes the publish.
	std::unique_ptr<Chunk> chunk; // LIFETIME-FIX5 MINOR-4
	if (bytes <= ChunkCapacity) { // LIFETIME-FIX5 MINOR-4
		if (m_output != nullptr) { // LIFETIME-FIX5 MINOR-4
			chunk = m_output->TakeRecycled(); // LIFETIME-FIX5 MINOR-4
		} else if (!m_free.empty()) { // LIFETIME-FIX5 MINOR-4
			chunk = std::move(m_free.back()); // LIFETIME-FIX5 MINOR-4
			m_free.pop_back(); // LIFETIME-FIX5 MINOR-4
		} // LIFETIME-FIX5 MINOR-4
	} // LIFETIME-FIX5 MINOR-4
	if (chunk == nullptr) { // LIFETIME-FIX5 MINOR-4
		chunk = std::make_unique<Chunk>(std::max(ChunkCapacity, RoundUp(bytes))); // LIFETIME-FIX5 MINOR-4: the throwing step, now before any state is published/mutated
	} // LIFETIME-FIX5 MINOR-4
	chunk->used   = 0; // LIFETIME-FIX5 MINOR-4: reset semantics identical to the old allocation point (recycled chunks carry stale used/arrays until here)
	chunk->arrays = chunk->capacity; // LIFETIME-FIX5 MINOR-4
	// Publish order on the success path is unchanged relative to the
	// recording thread: the previous chunk is Push()-published before
	// recording into the new chunk resumes, and m_current is nulled
	// immediately after Push so there is no window in which this thread
	// can write into the published chunk (the new chunk is still only
	// the local `chunk` at this point, invisible to the consumer).
	if (m_current != nullptr && m_output != nullptr) { // LIFETIME-FIX5 MINOR-4
		m_output->Push(std::move(m_chunks.back())); // LIFETIME-FIX5 MINOR-4 // LIFETIME-FIX6: unique_ptr move-construction into the queue slot is noexcept, so Push cannot throw after the slot becomes visible; coherence rests on that guarantee, not on partial-construction recovery
		m_current = nullptr; // LIFETIME-FIX5 MINOR-4: immediately after Push -- never name a published chunk again
		m_chunks.clear(); // LIFETIME-FIX5 MINOR-4
	} // LIFETIME-FIX5 MINOR-4
	m_chunks.push_back(std::move(chunk)); // LIFETIME-FIX5 MINOR-4: if this throws, the local chunk is freed unowned and m_current is either nullptr (post-publish) or still the intact previous chunk (no-output mode) -- never a dangling/freed chunk
	m_current = m_chunks.back().get(); // LIFETIME-FIX5 MINOR-4: assigned only after push_back succeeds, so it always names a chunk owned by m_chunks
}

void CommandStream::Publish() {
	EXIT_IF(m_output == nullptr);
	if (m_current != nullptr) {
		_mm_sfence();
		m_output->Push(std::move(m_chunks.back()));
		m_chunks.clear();
		m_current = nullptr;
	}
}

std::vector<std::unique_ptr<CommandStream::Chunk>> CommandStream::TakeChunks() {
	EXIT_IF(m_output != nullptr);
	std::vector<std::unique_ptr<Chunk>> chunks;
	chunks.swap(m_chunks);
	m_current = nullptr;
	return chunks;
}

void CommandStream::Recycle(std::unique_ptr<Chunk> chunk) {
	if (chunk->capacity == ChunkCapacity) {
		m_free.push_back(std::move(chunk));
	}
}

void CommandChunkQueue::Recycle(ChunkPtr chunk) {
	if (chunk->capacity != CommandStream::ChunkCapacity) {
		return;
	}
	(void)m_recycled.TryPush(chunk);
}

namespace {

thread_local uint64_t t_recorded_barriers = 0;

// Refcounts of pipelines bound into not-yet-submitted stream segments.
std::mutex                          t_pin_mutex;
std::unordered_map<VkPipeline, uint32_t> t_pinned_pipelines;

// PIN-DESIGN: refcounts of descriptor sets bound into stream segments
// whose ReplayBindState::Bind entry is still live. Separate leaf mutex
// (same discipline as t_pin_mutex: map op only, never held across any
// other lock/Vulkan call), so record-thread Pin/heap-query and
// replay-thread Unpin cannot deadlock against each other or the heap.
std::mutex                              t_descriptor_pin_mutex; // PIN-DESIGN
std::unordered_map<VkDescriptorSet, uint32_t> t_pinned_descriptor_sets; // PIN-DESIGN

} // namespace

void PinStreamPipeline(vk::Pipeline pipeline) {
	if (pipeline == nullptr) return;
	std::scoped_lock lock(t_pin_mutex);
	++t_pinned_pipelines[static_cast<VkPipeline>(pipeline)];
}

void UnpinStreamPipeline(vk::Pipeline pipeline) {
	if (pipeline == nullptr) return;
	std::scoped_lock lock(t_pin_mutex);
	if (auto found = t_pinned_pipelines.find(static_cast<VkPipeline>(pipeline));
	    found != t_pinned_pipelines.end() && --found->second == 0) {
		t_pinned_pipelines.erase(found);
	}
}

bool StreamPipelinePinned(vk::Pipeline pipeline) {
	if (pipeline == nullptr) return false;
	std::scoped_lock lock(t_pin_mutex);
	return t_pinned_pipelines.contains(static_cast<VkPipeline>(pipeline));
}

// PIN-DESIGN: thread-safe (record thread pins/queries, replay thread
// unpins at prune/evict/destruction). Null is a no-op both ways, so a
// null single_set (updateAndBind of a failed alloc) stays symmetric.
void PinStreamDescriptorSet(vk::DescriptorSet set) { // PIN-DESIGN
	if (set == nullptr) return; // PIN-DESIGN
	std::scoped_lock lock(t_descriptor_pin_mutex); // PIN-DESIGN
	++t_pinned_descriptor_sets[static_cast<VkDescriptorSet>(set)]; // PIN-DESIGN
}

void UnpinStreamDescriptorSet(vk::DescriptorSet set) { // PIN-DESIGN
	if (set == nullptr) return; // PIN-DESIGN
	std::scoped_lock lock(t_descriptor_pin_mutex); // PIN-DESIGN
	if (auto found = t_pinned_descriptor_sets.find(static_cast<VkDescriptorSet>(set));
	    found != t_pinned_descriptor_sets.end() && --found->second == 0) {
		t_pinned_descriptor_sets.erase(found); // PIN-DESIGN
	}
}

bool StreamDescriptorSetPinned(vk::DescriptorSet set) { // PIN-DESIGN
	if (set == nullptr) return false; // PIN-DESIGN
	std::scoped_lock lock(t_descriptor_pin_mutex); // PIN-DESIGN
	return t_pinned_descriptor_sets.contains(static_cast<VkDescriptorSet>(set)); // PIN-DESIGN
}

uint64_t CommandRecorder::RecordedBarriers() noexcept {
	return t_recorded_barriers;
}

void CommandRecorder::StampGpu(Common::FrameProfile::GpuOp op) const {
	FrameGpuTimer::StampActive(*this, op);
}

void CommandRecorder::pipelineBarrier(vk::PipelineStageFlags src_stages,
                                      vk::PipelineStageFlags dst_stages,
                                      vk::DependencyFlags dependency, uint32_t memory_count,
                                      const vk::MemoryBarrier* memory, uint32_t buffer_count,
                                      const vk::BufferMemoryBarrier* buffers,
                                      uint32_t image_count, const vk::ImageMemoryBarrier* images) const {
	const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Barrier);
	KYTY_FRAME_STAGE(Barriers);
	Common::FrameProfile::Count(Common::FrameProfile::Counter::Barriers);
	++t_recorded_barriers;
	if (m_stream == nullptr) {
		m_direct.pipelineBarrier(src_stages, dst_stages, dependency, memory_count, memory,
		                         buffer_count, buffers, image_count, images);
		return;
	}
	EXIT_IF((memory_count != 0 && memory->pNext != nullptr) ||
	        (buffer_count != 0 && buffers->pNext != nullptr) ||
	        (image_count != 0 && images->pNext != nullptr));
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::MemoryBarrier) * memory_count) +
	                  CommandStream::RoundUp(sizeof(vk::BufferMemoryBarrier) * buffer_count) +
	                  CommandStream::RoundUp(sizeof(vk::ImageMemoryBarrier) * image_count) + 128);
	const auto* memory_copy = m_stream->CopyUnchecked(memory, memory_count);
	const auto* buffer_copy = m_stream->CopyUnchecked(buffers, buffer_count);
	const auto* image_copy  = m_stream->CopyUnchecked(images, image_count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.pipelineBarrier(src_stages, dst_stages, dependency, memory_count, memory_copy,
		                  buffer_count, buffer_copy, image_count, image_copy);
	});
}

void CommandRecorder::pipelineBarrier2(const vk::DependencyInfo& dependency) const {
	const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Barrier);
	KYTY_FRAME_STAGE(Barriers);
	Common::FrameProfile::Count(Common::FrameProfile::Counter::Barriers);
	++t_recorded_barriers;
	if (m_stream == nullptr) {
		m_direct.pipelineBarrier2(dependency);
		return;
	}
	EXIT_IF(dependency.pNext != nullptr);
	m_stream->Reserve(
	    CommandStream::RoundUp(sizeof(vk::DependencyInfo)) +
	    CommandStream::RoundUp(sizeof(vk::MemoryBarrier2) * dependency.memoryBarrierCount) +
	    CommandStream::RoundUp(sizeof(vk::BufferMemoryBarrier2) *
	                           dependency.bufferMemoryBarrierCount) +
	    CommandStream::RoundUp(sizeof(vk::ImageMemoryBarrier2) * dependency.imageMemoryBarrierCount) +
	    128);
	auto* copy                  = m_stream->CopyUnchecked(&dependency, 1);
	copy->pMemoryBarriers       = m_stream->CopyUnchecked(dependency.pMemoryBarriers,
	                                                      dependency.memoryBarrierCount);
	copy->pBufferMemoryBarriers = m_stream->CopyUnchecked(dependency.pBufferMemoryBarriers,
	                                                      dependency.bufferMemoryBarrierCount);
	copy->pImageMemoryBarriers  = m_stream->CopyUnchecked(dependency.pImageMemoryBarriers,
	                                                      dependency.imageMemoryBarrierCount);
	const vk::DependencyInfo* info = copy;
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) { c.pipelineBarrier2(info); });
}

void CommandRecorder::bindDescriptorSets(vk::PipelineBindPoint bind_point,
                                         vk::PipelineLayout layout, uint32_t first_set,
                                         uint32_t set_count, const vk::DescriptorSet* sets,
                                         uint32_t        dynamic_count,
                                         const uint32_t* dynamic_offsets) const {
	if (m_stream == nullptr) {
		m_direct.bindDescriptorSets(bind_point, layout, first_set, set_count, sets, dynamic_count,
		                            dynamic_offsets);
		return; // PIN-DESIGN: direct mode takes no pins (rebind inert)
	}
	// PIN-DESIGN: pin-before-record (mirrors bindPipeline): one pin per
	// set, released when the tracked Bind entry is pruned/evicted at
	// replay. Recorder is no-throw here (-fno-exceptions; alloc failure
	// is process-fatal), so no pin-leak window opens between pin and
	// the track entry below.
	if (sets != nullptr) { // PIN-DESIGN
		for (uint32_t i = 0; i < set_count; ++i) PinStreamDescriptorSet(sets[i]); // PIN-DESIGN
	} // PIN-DESIGN
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::DescriptorSet) * set_count) +
	                  CommandStream::RoundUp(sizeof(uint32_t) * dynamic_count) + 512); // RECORDER-REBIND: slop covers opaque record + track entry in the same chunk as the copies below
	const auto* sets_copy    = m_stream->CopyUnchecked(sets, set_count);
	const auto* offsets_copy = m_stream->CopyUnchecked(dynamic_offsets, dynamic_count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.bindDescriptorSets(bind_point, layout, first_set, set_count, sets_copy, dynamic_count,
		                     offsets_copy);
	});
	auto* tracked             = m_stream->RecordSpecial<CommandStream::BindDescriptorSetsRecord>( // RECORDER-REBIND
	    CommandStream::RecordKind::TrackBindDescriptorSets); // RECORDER-REBIND
	tracked->bind_point       = bind_point; // RECORDER-REBIND
	tracked->layout           = layout; // RECORDER-REBIND
	tracked->first_set        = first_set; // RECORDER-REBIND
	tracked->set_count        = set_count; // RECORDER-REBIND
	tracked->dynamic_count    = dynamic_count; // RECORDER-REBIND
	tracked->sets             = sets_copy; // RECORDER-REBIND
	tracked->dynamic_offsets  = offsets_copy; // RECORDER-REBIND
}

static const vk::WriteDescriptorSet* CopyDescriptorWrites(CommandStream& stream, uint32_t write_count,
                                                          const vk::WriteDescriptorSet* writes) {
	size_t bytes = CommandStream::RoundUp(sizeof(vk::WriteDescriptorSet) * write_count) + 512; // RECORDER-REBIND: slop covers the opaque record + track entry in the same chunk as the copies below
	for (uint32_t i = 0; i < write_count; i++) {
		const auto& write = writes[i];
		EXIT_IF(write.pNext != nullptr);
		if (write.pBufferInfo != nullptr) {
			bytes += CommandStream::RoundUp(sizeof(vk::DescriptorBufferInfo) * write.descriptorCount);
		}
		if (write.pImageInfo != nullptr) {
			bytes += CommandStream::RoundUp(sizeof(vk::DescriptorImageInfo) * write.descriptorCount);
		}
		if (write.pTexelBufferView != nullptr) {
			bytes += CommandStream::RoundUp(sizeof(vk::BufferView) * write.descriptorCount);
		}
	}
	stream.Reserve(bytes);
	auto* copy = stream.CopyUnchecked(writes, write_count);
	for (uint32_t i = 0; i < write_count; i++) {
		auto& write = copy[i];
		if (write.pBufferInfo != nullptr) {
			write.pBufferInfo = stream.CopyUnchecked(write.pBufferInfo, write.descriptorCount);
		}
		if (write.pImageInfo != nullptr) {
			write.pImageInfo = stream.CopyUnchecked(write.pImageInfo, write.descriptorCount);
		}
		if (write.pTexelBufferView != nullptr) {
			write.pTexelBufferView =
			    stream.CopyUnchecked(write.pTexelBufferView, write.descriptorCount);
		}
	}
	return copy;
}

void CommandRecorder::updateAndBindDescriptorSet(vk::Device device, vk::PipelineBindPoint bind_point,
                                                 vk::PipelineLayout layout, uint32_t first_set,
                                                 vk::DescriptorSet set, uint32_t write_count,
                                                 const vk::WriteDescriptorSet* writes) const {
	if (m_stream == nullptr) {
		device.updateDescriptorSets(write_count, writes, 0, nullptr);
		m_direct.bindDescriptorSets(bind_point, layout, first_set, 1, &set, 0, nullptr);
		return; // PIN-DESIGN: direct mode takes no pins (rebind inert)
	}
	PinStreamDescriptorSet(set); // PIN-DESIGN: pin-before-record; released at prune/evict of the tracked Bind entry
	const auto* writes_copy = CopyDescriptorWrites(*m_stream, write_count, writes);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		device.updateDescriptorSets(write_count, writes_copy, 0, nullptr);
		c.bindDescriptorSets(bind_point, layout, first_set, 1, &set, 0, nullptr);
	});
	auto* tracked            = m_stream->RecordSpecial<CommandStream::BindDescriptorSetsRecord>( // RECORDER-REBIND
	    CommandStream::RecordKind::TrackBindDescriptorSets); // RECORDER-REBIND
	tracked->bind_point      = bind_point; // RECORDER-REBIND
	tracked->layout          = layout; // RECORDER-REBIND
	tracked->first_set       = first_set; // RECORDER-REBIND
	tracked->set_count       = 1; // RECORDER-REBIND
	tracked->single_set      = set; // RECORDER-REBIND: by value; rebind re-emits the bind only (update already applied to the set by the opaque command above)
}

void CommandRecorder::updateWithTemplateAndBindDescriptorSet(vk::Device device,
                                                             vk::DescriptorUpdateTemplate update_template,
                                                             vk::PipelineBindPoint bind_point, vk::PipelineLayout layout,
                                                             uint32_t first_set, vk::DescriptorSet set, const void* data,
                                                             size_t size) const {
	if (m_stream == nullptr) {
		device.updateDescriptorSetWithTemplate(set, update_template, data);
		m_direct.bindDescriptorSets(bind_point, layout, first_set, 1, &set, 0, nullptr);
		return; // PIN-DESIGN: direct mode takes no pins (rebind inert)
	}
	PinStreamDescriptorSet(set); // PIN-DESIGN: pin-before-record; released at prune/evict of the tracked Bind entry
	m_stream->Reserve(CommandStream::RoundUp(size) + 512); // RECORDER-UNIFY MINOR(a): was 128; slop must cover opaque record (<=128) + track entry (<=384, static_asserted in header) in the same chunk as data_copy
	const void* data_copy = m_stream->CopyUnchecked(static_cast<const std::byte*>(data), size);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		device.updateDescriptorSetWithTemplate(set, update_template, data_copy);
		c.bindDescriptorSets(bind_point, layout, first_set, 1, &set, 0, nullptr);
	});
	auto* tracked            = m_stream->RecordSpecial<CommandStream::BindDescriptorSetsRecord>( // RECORDER-REBIND
	    CommandStream::RecordKind::TrackBindDescriptorSets); // RECORDER-REBIND
	tracked->bind_point      = bind_point; // RECORDER-REBIND
	tracked->layout          = layout; // RECORDER-REBIND
	tracked->first_set       = first_set; // RECORDER-REBIND
	tracked->set_count       = 1; // RECORDER-REBIND
	tracked->single_set      = set; // RECORDER-REBIND: by value; rebind re-emits the bind only (template update already applied to the set above)
}

void CommandRecorder::pushDescriptorSetKHR(vk::PipelineBindPoint bind_point,
                                           vk::PipelineLayout layout, uint32_t set,
                                           uint32_t                      write_count,
                                           const vk::WriteDescriptorSet* writes) const {
	if (m_stream == nullptr) {
		m_direct.pushDescriptorSetKHR(bind_point, layout, set, write_count, writes);
		return;
	}
	// PIN-DESIGN: NO pin here -- push writes carry no live VkDescriptorSet
	// (writes[].dstSet is meaningless for push), so there is no handle a
	// later rebind could emit; the tracked PushWrites entry owns copies.
	const auto* writes_copy = CopyDescriptorWrites(*m_stream, write_count, writes);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.pushDescriptorSetKHR(bind_point, layout, set, write_count, writes_copy);
	});
	auto* tracked         = m_stream->RecordSpecial<CommandStream::PushDescriptorSetRecord>( // RECORDER-REBIND
	    CommandStream::RecordKind::TrackPushDescriptorSet); // RECORDER-REBIND
	tracked->bind_point   = bind_point; // RECORDER-REBIND
	tracked->layout       = layout; // RECORDER-REBIND
	tracked->set          = set; // RECORDER-REBIND
	tracked->write_count  = write_count; // RECORDER-REBIND
	tracked->writes       = writes_copy; // RECORDER-REBIND: same chunk (CopyDescriptorWrites slop); Replay deep-copies
}

void CommandRecorder::pushDescriptorSetWithTemplateKHR(vk::DescriptorUpdateTemplate update_template,
                                                       vk::PipelineLayout layout, uint32_t set,
                                                       const void* data, size_t size) const {
	if (m_stream == nullptr) {
		m_direct.pushDescriptorSetWithTemplateKHR(update_template, layout, set, data);
		return;
	}
	// PIN-DESIGN: NO pin here -- push-with-template writes into the
	// command buffer's implicit set; no VkDescriptorSet handle exists
	// for a later rebind to emit (the tracked entry owns the data copy).
	m_stream->Reserve(CommandStream::RoundUp(size) + 512); // RECORDER-REBIND: slop covers opaque record + track entry in the same chunk as data_copy
	const void* data_copy = m_stream->CopyUnchecked(static_cast<const std::byte*>(data), size);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.pushDescriptorSetWithTemplateKHR(update_template, layout, set, data_copy);
	});
	auto* tracked             = m_stream->RecordSpecial<CommandStream::PushDescriptorSetWithTemplateRecord>( // RECORDER-REBIND
	    CommandStream::RecordKind::TrackPushDescriptorSetWithTemplate); // RECORDER-REBIND
	tracked->update_template  = update_template; // RECORDER-REBIND
	tracked->layout           = layout; // RECORDER-REBIND
	tracked->set              = set; // RECORDER-REBIND
	tracked->size             = size; // RECORDER-REBIND
	tracked->data             = static_cast<const std::byte*>(data_copy); // RECORDER-REBIND
}

void CommandRecorder::pushConstants(vk::PipelineLayout layout, vk::ShaderStageFlags stages,
                                    uint32_t offset, uint32_t size, const void* values) const {
	if (m_stream == nullptr) {
		m_direct.pushConstants(layout, stages, offset, size, values);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(size) + 512); // RECORDER-REBIND: slop covers opaque record + track entry in the same chunk as values_copy
	const auto* values_copy = m_stream->CopyUnchecked(static_cast<const std::byte*>(values), size);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.pushConstants(layout, stages, offset, size, values_copy);
	});
	auto* tracked         = m_stream->RecordSpecial<CommandStream::PushConstantsRecord>( // RECORDER-REBIND
	    CommandStream::RecordKind::TrackPushConstants); // RECORDER-REBIND
	tracked->layout       = layout; // RECORDER-REBIND
	tracked->stages       = stages; // RECORDER-REBIND
	tracked->offset       = offset; // RECORDER-REBIND
	tracked->size         = size; // RECORDER-REBIND
	tracked->values       = values_copy; // RECORDER-REBIND: same chunk; Replay copies the bytes
}

void CommandRecorder::beginRendering(const vk::RenderingInfo& rendering) const {
	const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Pass);
	if (m_stream == nullptr) {
		m_direct.beginRendering(rendering);
		return;
	}
	EXIT_IF(rendering.pNext != nullptr);
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::RenderingInfo)) +
	                  CommandStream::RoundUp(sizeof(vk::RenderingAttachmentInfo) *
	                                         rendering.colorAttachmentCount) +
	                  2 * CommandStream::RoundUp(sizeof(vk::RenderingAttachmentInfo)) + 128);
	auto* copy               = m_stream->CopyUnchecked(&rendering, 1);
	copy->pColorAttachments  = m_stream->CopyUnchecked(rendering.pColorAttachments,
	                                                   rendering.colorAttachmentCount);
	copy->pDepthAttachment   = m_stream->CopyUnchecked(rendering.pDepthAttachment, 1);
	copy->pStencilAttachment = m_stream->CopyUnchecked(rendering.pStencilAttachment, 1);
	const vk::RenderingInfo* info = copy;
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) { c.beginRendering(info); });
}

void CommandRecorder::bindVertexBuffers2(uint32_t first, uint32_t count,
                                         const vk::Buffer* buffers, const vk::DeviceSize* offsets,
                                         const vk::DeviceSize* sizes,
                                         const vk::DeviceSize* strides) const {
	if (m_stream == nullptr) {
		m_direct.bindVertexBuffers2(first, count, buffers, offsets, sizes, strides);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::Buffer) * count) +
	                  3 * CommandStream::RoundUp(sizeof(vk::DeviceSize) * count) + 128);
	const auto* buffers_copy = m_stream->CopyUnchecked(buffers, count);
	const auto* offsets_copy = m_stream->CopyUnchecked(offsets, count);
	const auto* sizes_copy   = m_stream->CopyUnchecked(sizes, count);
	const auto* strides_copy = m_stream->CopyUnchecked(strides, count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.bindVertexBuffers2(first, count, buffers_copy, offsets_copy, sizes_copy, strides_copy);
	});
}

void CommandRecorder::copyBuffer(vk::Buffer source, vk::Buffer destination, uint32_t count,
                                 const vk::BufferCopy* regions) const {
	const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Copy);
	if (m_stream == nullptr) {
		m_direct.copyBuffer(source, destination, count, regions);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::BufferCopy) * count) + 128);
	const auto* copy = m_stream->CopyUnchecked(regions, count);
	m_stream->RecordUnchecked(
	    [=](vk::CommandBuffer c) { c.copyBuffer(source, destination, count, copy); });
}

void CommandRecorder::copyImage(vk::Image source, vk::ImageLayout source_layout,
                                vk::Image destination, vk::ImageLayout destination_layout,
                                uint32_t count, const vk::ImageCopy* regions) const {
	const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Copy);
	if (m_stream == nullptr) {
		m_direct.copyImage(source, source_layout, destination, destination_layout, count,
		                   regions);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::ImageCopy) * count) + 128);
	const auto* copy = m_stream->CopyUnchecked(regions, count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.copyImage(source, source_layout, destination, destination_layout, count, copy);
	});
}

void CommandRecorder::resolveImage(vk::Image source, vk::ImageLayout source_layout,
                                   vk::Image destination, vk::ImageLayout destination_layout,
                                   uint32_t count, const vk::ImageResolve* regions) const {
	const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Copy);
	if (m_stream == nullptr) {
		m_direct.resolveImage(source, source_layout, destination, destination_layout, count,
		                      regions);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::ImageResolve) * count) + 128);
	const auto* copy = m_stream->CopyUnchecked(regions, count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.resolveImage(source, source_layout, destination, destination_layout, count, copy);
	});
}

void CommandRecorder::blitImage(vk::Image source, vk::ImageLayout source_layout,
                                vk::Image destination, vk::ImageLayout destination_layout,
                                uint32_t count, const vk::ImageBlit* regions,
                                vk::Filter filter) const {
	const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Copy);
	if (m_stream == nullptr) {
		m_direct.blitImage(source, source_layout, destination, destination_layout, count, regions,
		                   filter);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::ImageBlit) * count) + 128);
	const auto* copy = m_stream->CopyUnchecked(regions, count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.blitImage(source, source_layout, destination, destination_layout, count, copy, filter);
	});
}

void CommandRecorder::copyImageToBuffer(vk::Image source, vk::ImageLayout source_layout,
                                        vk::Buffer destination, uint32_t count,
                                        const vk::BufferImageCopy* regions) const {
	const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Copy);
	if (m_stream == nullptr) {
		m_direct.copyImageToBuffer(source, source_layout, destination, count, regions);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::BufferImageCopy) * count) + 128);
	const auto* copy = m_stream->CopyUnchecked(regions, count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.copyImageToBuffer(source, source_layout, destination, count, copy);
	});
}

void CommandRecorder::copyBufferToImage(vk::Buffer source, vk::Image destination,
                                        vk::ImageLayout destination_layout, uint32_t count,
                                        const vk::BufferImageCopy* regions) const {
	const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Copy);
	if (m_stream == nullptr) {
		m_direct.copyBufferToImage(source, destination, destination_layout, count, regions);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::BufferImageCopy) * count) + 128);
	const auto* copy = m_stream->CopyUnchecked(regions, count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.copyBufferToImage(source, destination, destination_layout, count, copy);
	});
}

void CommandRecorder::clearColorImage(vk::Image image, vk::ImageLayout layout,
                                      const vk::ClearColorValue* color, uint32_t range_count,
                                      const vk::ImageSubresourceRange* ranges) const {
	const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Copy);
	if (m_stream == nullptr) {
		m_direct.clearColorImage(image, layout, color, range_count, ranges);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::ClearColorValue)) +
	                  CommandStream::RoundUp(sizeof(vk::ImageSubresourceRange) * range_count) + 128);
	const auto* color_copy  = m_stream->CopyUnchecked(color, 1);
	const auto* ranges_copy = m_stream->CopyUnchecked(ranges, range_count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.clearColorImage(image, layout, color_copy, range_count, ranges_copy);
	});
}

void CommandRecorder::clearDepthStencilImage(vk::Image image, vk::ImageLayout layout,
                                             const vk::ClearDepthStencilValue* value,
                                             uint32_t                          range_count,
                                             const vk::ImageSubresourceRange*  ranges) const {
	const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Copy);
	if (m_stream == nullptr) {
		m_direct.clearDepthStencilImage(image, layout, value, range_count, ranges);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::ClearDepthStencilValue)) +
	                  CommandStream::RoundUp(sizeof(vk::ImageSubresourceRange) * range_count) + 128);
	const auto* value_copy  = m_stream->CopyUnchecked(value, 1);
	const auto* ranges_copy = m_stream->CopyUnchecked(ranges, range_count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) {
		c.clearDepthStencilImage(image, layout, value_copy, range_count, ranges_copy);
	});
}

void CommandRecorder::setViewport(uint32_t first, uint32_t count,
                                  const vk::Viewport* viewports) const {
	if (m_stream == nullptr) {
		m_direct.setViewport(first, count, viewports);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::Viewport) * count) + 128);
	const auto* copy = m_stream->CopyUnchecked(viewports, count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) { c.setViewport(first, count, copy); });
}

void CommandRecorder::setScissor(uint32_t first, uint32_t count, const vk::Rect2D* scissors) const {
	if (m_stream == nullptr) {
		m_direct.setScissor(first, count, scissors);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::Rect2D) * count) + 128);
	const auto* copy = m_stream->CopyUnchecked(scissors, count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) { c.setScissor(first, count, copy); });
}

void CommandRecorder::setViewportWithCount(uint32_t count, const vk::Viewport* viewports) const {
	if (m_stream == nullptr) {
		m_direct.setViewportWithCount(count, viewports);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::Viewport) * count) + 128);
	const auto* copy = m_stream->CopyUnchecked(viewports, count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) { c.setViewportWithCount(count, copy); });
}

void CommandRecorder::setScissorWithCount(uint32_t count, const vk::Rect2D* scissors) const {
	if (m_stream == nullptr) {
		m_direct.setScissorWithCount(count, scissors);
		return;
	}
	m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::Rect2D) * count) + 128);
	const auto* copy = m_stream->CopyUnchecked(scissors, count);
	m_stream->RecordUnchecked([=](vk::CommandBuffer c) { c.setScissorWithCount(count, copy); });
}

}
