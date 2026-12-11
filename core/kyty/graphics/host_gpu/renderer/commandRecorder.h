#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDRECORDER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDRECORDER_H_

#include "common/assert.h"
#include "common/common.h"
#include "common/frameProfile.h"
#include "common/spscQueue.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <variant> // RECORDER-UNIFY
#include <vector>

namespace Libs::Graphics {

class CommandChunkQueue;

// PIN-DESIGN: refcounted pins for descriptor sets bound into a command
// stream. Mirrors PinStreamPipeline below/internally: a global registry
// guarded by its own leaf mutex in commandRecorder.cpp, because
// CommandRecorder holds only a CommandStream*/VkCommandBuffer (no
// GraphicContext/DescriptorHeap access; including renderContext.h here
// would cycle) and pins are taken on the RECORD thread but released on
// the REPLAY thread while DescriptorHeap reclaim paths (record thread)
// must query them. DescriptorHeap::PinDescriptorSet/UnpinDescriptorSet/
// DescriptorSetPinned (descriptorHeap.h) are heap-side aliases onto this
// same registry, so recorder and heap always see one refcount per set.
void PinStreamDescriptorSet(vk::DescriptorSet set);
void UnpinStreamDescriptorSet(vk::DescriptorSet set);
[[nodiscard]] bool StreamDescriptorSetPinned(vk::DescriptorSet set);

class CommandStream {
public:
	struct Chunk {
		explicit Chunk(size_t capacity);
		~Chunk();
		KYTY_CLASS_NO_COPY(Chunk);

		std::byte* data     = nullptr;
		size_t     capacity = 0;
		size_t     used     = 0;
		size_t     arrays   = 0;
	};

	// RECORDER-REBIND: Track* kinds are tracking-only entries appended after
	// the opaque Command that performs the bind/push. Replay updates
	// ReplayBindState from them (never executes, never acquires a buffer),
	// so a later segment/chunk acquires + rebinds the last-bound state.
	enum class RecordKind : uint32_t {
		Command,
		Submit,
		TrimPool,
		BindPipeline,
		TrackBindDescriptorSets, // RECORDER-REBIND
		TrackPushConstants, // RECORDER-REBIND
		TrackPushDescriptorSet, // RECORDER-REBIND
		TrackPushDescriptorSetWithTemplate // RECORDER-REBIND
	};

	struct Entry {
		using Fn = void (*)(vk::CommandBuffer command, const void* payload);
		Fn         fn   = nullptr;
		uint32_t   size = 0;
		RecordKind kind = RecordKind::Command;

		[[nodiscard]] const void* Payload() const noexcept {
			return reinterpret_cast<const std::byte*>(this) + sizeof(Entry);
		}
	};
	static_assert(sizeof(Entry) == 16);

	// Payload of a BindPipeline entry. Unlike the opaque Command lambdas,
	// the replay loop needs the bind point and handle so it can re-emit the
	// bind when a submission boundary (Submit/Flush recorded between the
	// guest-side bind and its draw) puts later entries on a fresh command
	// buffer: a draw recorded on a buffer that never saw a bind dereferences
	// a null pipeline in RADV (Class H).
	struct BindRecord {
		vk::Pipeline        pipeline {};
		vk::PipelineBindPoint bind_point {};
	};

	// RECORDER-REBIND payloads. Pointer fields name chunk-array copies made
	// by the recording call (sets/offsets/values/writes/data); the recording
	// methods Reserve enough slack that the opaque record and this track
	// entry land in the SAME chunk as those copies, so the pointers are
	// valid when Replay processes the track entry (the chunk is recycled
	// only after its Replay returns). Replay copies the pointee into
	// ReplayBindState-owned storage, so nothing dangles across chunks.
	// For the update+bind variants (single set, already updated by the
	// preamble opaque command) `sets` is nullptr and `single_set` carries
	// the handle by value; rebind then re-emits the bind only (set contents
	// persist in the VkDescriptorSet object).
	struct BindDescriptorSetsRecord { // RECORDER-REBIND
		const vk::DescriptorSet*  sets            = nullptr;
		const uint32_t*           dynamic_offsets = nullptr;
		vk::DescriptorSet         single_set {};
		vk::PipelineLayout        layout {};
		uint32_t                  first_set    = 0;
		uint32_t                  set_count    = 0;
		uint32_t                  dynamic_count = 0;
		vk::PipelineBindPoint     bind_point {};
	};
	struct PushConstantsRecord { // RECORDER-REBIND
		const std::byte*        values = nullptr;
		vk::PipelineLayout      layout {};
		uint32_t                offset = 0;
		uint32_t                size   = 0;
		vk::ShaderStageFlags    stages {};
	};
	struct PushDescriptorSetRecord { // RECORDER-REBIND
		const vk::WriteDescriptorSet* writes = nullptr;
		vk::PipelineLayout            layout {};
		uint32_t                      set         = 0;
		uint32_t                      write_count = 0;
		vk::PipelineBindPoint         bind_point {};
	};
	struct PushDescriptorSetWithTemplateRecord { // RECORDER-REBIND
		const std::byte*              data = nullptr;
		vk::DescriptorUpdateTemplate  update_template {};
		vk::PipelineLayout            layout {};
		uint32_t                      set  = 0;
		size_t                        size = 0;
	};

	// Bind/pin state that must survive across chunk replays (one submission
	// can span several chunks): the last pipeline bound per bind point, for
	// re-emission on a fresh buffer, and every handle pinned by a bind in
	// the current segment, released by the scheduler once the segment's
	// submit has completed.
	struct ReplayBindState {
		struct Bound {
			vk::PipelineBindPoint bind_point {};
			vk::Pipeline          pipeline {};
		};
		// RECORDER-UNIFY (RECORDER-REBIND-REVIEW section 3 MAJOR): binds,
		// push-descriptor writes and push-template writes used to live in
		// three separate lists that were never cross-pruned, and rebind
		// re-emitted whole categories (binds before pushes), so the
		// chronology push(A) -> bind(B) on one slot replayed as bind(B)
		// then push(A) and A wrongly won. All three are now ONE ordered
		// variant list (descriptor_state below), appended in recorded
		// order and cross-pruned on insert (see append_descriptor_state
		// in Replay): an entry fully covering an existing entry's slot
		// range [first_set, first_set+SlotCount()) at the same bind point
		// erases it, partial overlaps are retained in order, and rebind
		// emits in list order, so the last writer wins per slot exactly
		// as recorded. The list is capped in total (oldest evicted) so a
		// session-long replay thread cannot grow it without bound;
		// eviction only degrades the rebind for evicted entries.
		struct Bind { // RECORDER-UNIFY (was BoundDescriptorSets)
			vk::PipelineBindPoint    bind_point {};
			vk::PipelineLayout       layout {};
			uint32_t                 first_set = 0;
			// PIN-DESIGN: `sets` doubles as the pin-handle list: one pin
			// per element was taken at stream-record time (refcounted, so
			// duplicates within/across entries count repeatedly) and is
			// released exactly when this entry leaves descriptor_state
			// (cross-prune, FIFO evict, or ~ReplayBindState below).
			std::vector<vk::DescriptorSet> sets; // PIN-DESIGN: pin handles (see above)
			std::vector<uint32_t>          dynamic_offsets;
			[[nodiscard]] uint32_t SlotCount() const noexcept { // RECORDER-UNIFY
				return static_cast<uint32_t>(sets.size());
			}
		};
		// RECORDER-REBIND: push constants are per-pipeline-layout state, so
		// entries are keyed by (layout, stages, offset, size); a repeat of
		// the same key replaces values and moves to the end, other keys
		// (different layout/offset) are retained and re-emitted in order.
		struct BoundPushConstants { // RECORDER-REBIND
			vk::PipelineLayout     layout {};
			vk::ShaderStageFlags   stages {};
			uint32_t               offset = 0;
			uint32_t               size   = 0;
			std::vector<std::byte> values;
		};
		// RECORDER-UNIFY: deep-copied push-descriptor writes (the writes'
		// info pointers are repointed at this entry's own vectors). Covers
		// exactly one slot (set), kept as first_set like Bind.
		struct PushWrites { // RECORDER-UNIFY (was BoundPushDescriptorSet)
			vk::PipelineBindPoint                 bind_point {};
			vk::PipelineLayout                    layout {};
			uint32_t                              first_set = 0;
			std::vector<vk::WriteDescriptorSet>       writes;
			std::vector<vk::DescriptorBufferInfo>     buffer_infos;
			std::vector<vk::DescriptorImageInfo>      image_infos;
			std::vector<vk::BufferView>               texel_views;
			[[nodiscard]] uint32_t SlotCount() const noexcept { return 1; } // RECORDER-UNIFY
		};
		// RECORDER-UNIFY: push with template, one slot. bind_point is
		// pruning bookkeeping only: vkCmdPushDescriptorSetWithTemplateKHR
		// takes no bind point (the template handle encodes it at create)
		// and neither the record payload nor the recorder API carries one,
		// so Replay tracks the in-repo sole creator's hardcoded
		// eGraphics (pipeline/descriptors.cpp createinfo). Emission goes
		// through the template handle unchanged.
		struct PushTemplate { // RECORDER-UNIFY (was BoundPushDescriptorSetWithTemplate)
			vk::PipelineBindPoint             bind_point {vk::PipelineBindPoint::eGraphics}; // RECORDER-UNIFY: see above
			vk::DescriptorUpdateTemplate      update_template {};
			vk::PipelineLayout                layout {};
			uint32_t                          first_set = 0;
			std::vector<std::byte>            data;
			[[nodiscard]] uint32_t SlotCount() const noexcept { return 1; } // RECORDER-UNIFY
		};
		// RECORDER-UNIFY: the ONE ordered descriptor-state list.
		using DescriptorStateEntry = std::variant<Bind, PushWrites, PushTemplate>;
		static constexpr size_t MaxTrackedDescriptorState = 128; // RECORDER-UNIFY: total across all three categories (was 128+64+64)
		static constexpr size_t MaxTrackedPushConstants   = 128; // RECORDER-REBIND
		// PIN-DESIGN: releases the pins of entries still live at state
		// destruction (local state at end of a bind_state-less Replay, or
		// the scheduler's session-long state at RecordingThread exit).
		// Entries pruned/evicted during life unpin at removal (see
		// append_descriptor_state), so each entry unpins exactly once.
		// ReplayBindState is only ever used by pointer/reference (never
		// copied/moved), so no double-release path exists.
		ReplayBindState() = default;                                 // PIN-REVIEW MINOR-4: explicit (deleted copy/move below suppress implicit default)
		ReplayBindState(const ReplayBindState&) = delete;            // PIN-REVIEW MINOR-4: dtor unpin exactly-once
		ReplayBindState& operator=(const ReplayBindState&) = delete; // PIN-REVIEW MINOR-4
		ReplayBindState(ReplayBindState&&) = delete;                 // PIN-REVIEW MINOR-4
		ReplayBindState& operator=(ReplayBindState&&) = delete;      // PIN-REVIEW MINOR-4
		~ReplayBindState() { // PIN-DESIGN
			for (const auto& entry: descriptor_state) {
				if (const auto* bind = std::get_if<Bind>(&entry)) {
					for (const auto set: bind->sets) UnpinStreamDescriptorSet(set); // PIN-DESIGN
				}
			}
		}
		std::vector<Bound>        bound;
		std::vector<vk::Pipeline> segment_pins;
		std::vector<DescriptorStateEntry> descriptor_state; // RECORDER-UNIFY
		std::vector<BoundPushConstants>   push_constants; // RECORDER-REBIND: unchanged, independent of descriptor binds (no cross-pruning)
	};

	static constexpr size_t ChunkCapacity = 64u * 1024u;
	static constexpr size_t Alignment     = 16;

	CommandStream() = default;
	explicit CommandStream(CommandChunkQueue* output): m_output(output) {}
	~CommandStream() = default;
	KYTY_CLASS_NO_COPY(CommandStream);

	void Reserve(size_t bytes) {
		if (m_current == nullptr || m_current->arrays - m_current->used < bytes) {
			NextChunk(bytes);
		}
	}

	template <typename T>
	[[nodiscard]] T* Copy(const T* source, size_t count) {
		static_assert(std::is_trivially_copyable_v<T>);
		if (count == 0 || source == nullptr) {
			return nullptr;
		}
		auto* target = static_cast<T*>(AllocateArray(sizeof(T) * count));
		std::memcpy(static_cast<void*>(target), source, sizeof(T) * count);
		return target;
	}

	// LIFETIME-FIX6: CopyUnchecked contract -- caller must have successfully Reserved in the same operation; after a caught Reserve/NextChunk throw, restart from Reserve (do not call Unchecked with m_current possibly null/intact-prev).
	template <typename T>
	[[nodiscard]] T* CopyUnchecked(const T* source, size_t count) {
		static_assert(std::is_trivially_copyable_v<T>);
		if (count == 0 || source == nullptr) {
			return nullptr;
		}
		m_current->arrays -= RoundUp(sizeof(T) * count);
		auto* target = reinterpret_cast<T*>(m_current->data + m_current->arrays);
		std::memcpy(static_cast<void*>(target), source, sizeof(T) * count);
		return target;
	}

	template <typename F>
	void Record(F&& function) {
		using Callable = std::decay_t<F>;
		static_assert(std::is_trivially_copyable_v<Callable> &&
		              std::is_trivially_destructible_v<Callable>);
		static_assert(alignof(Callable) <= Alignment);
		constexpr auto size = RoundUp(sizeof(Entry) + sizeof(Callable));
		auto*          record = static_cast<Entry*>(Allocate(size));
		record->fn            = [](vk::CommandBuffer command, const void* payload) {
			(*static_cast<const Callable*>(payload))(command);
		};
		record->size = static_cast<uint32_t>(size);
		record->kind = RecordKind::Command;
		::new (const_cast<void*>(record->Payload())) Callable(std::forward<F>(function));
		m_commands++;
	}

	// LIFETIME-FIX6: RecordUnchecked contract -- caller must have successfully Reserved in the same operation; after a caught Reserve/NextChunk throw, restart from Reserve (do not call Unchecked with m_current possibly null/intact-prev).
	template <typename F>
	void RecordUnchecked(F&& function) {
		using Callable = std::decay_t<F>;
		static_assert(std::is_trivially_copyable_v<Callable> &&
		              std::is_trivially_destructible_v<Callable>);
		static_assert(alignof(Callable) <= Alignment);
		constexpr auto size = RoundUp(sizeof(Entry) + sizeof(Callable));
		static_assert(size <= 128);
		auto* record = reinterpret_cast<Entry*>(m_current->data + m_current->used);
		m_current->used += size;
		record->fn = [](vk::CommandBuffer command, const void* payload) {
			(*static_cast<const Callable*>(payload))(command);
		};
		record->size = static_cast<uint32_t>(size);
		record->kind = RecordKind::Command;
		::new (const_cast<void*>(record->Payload())) Callable(std::forward<F>(function));
		m_commands++;
	}

	template <typename T>
	[[nodiscard]] T* RecordSpecial(RecordKind kind) {
		static_assert(std::is_trivially_copyable_v<T> && alignof(T) <= Alignment);
		static_assert(std::is_nothrow_default_constructible_v<T> && // LIFETIME-FIX5 MINOR-3: payload is constructed in-place after the entry store is visible; a throwing/non-trivial payload would leave a torn record (mirrors Record's trivially-destructible assert at Record above)
		              std::is_trivially_destructible_v<T>); // LIFETIME-FIX5 MINOR-3
		constexpr auto size = RoundUp(sizeof(Entry) + sizeof(T));
		auto*          record = static_cast<Entry*>(Allocate(size));
		record->fn            = nullptr;
		record->size          = static_cast<uint32_t>(size);
		record->kind          = kind;
		return ::new (const_cast<void*>(record->Payload())) T {};
	}

	void Publish();
	[[nodiscard]] std::vector<std::unique_ptr<Chunk>> TakeChunks();
	void Recycle(std::unique_ptr<Chunk> chunk);

	[[nodiscard]] uint64_t CommandCount() const noexcept { return m_commands; }

	template <typename Acquire, typename Special>
	static void Replay(const Chunk& chunk, Acquire&& acquire, Special&& special,
	                   ReplayBindState* bind_state = nullptr) {
		ReplayBindState  local_state;
		auto&            state = bind_state != nullptr ? *bind_state : local_state;
		size_t            offset = 0;
		vk::CommandBuffer current {};
		// RECORDER-UNIFY: restore order is pipelines, then the unified
		// descriptor_state in LIST (recorded) order, then push constants
		// (independent Vulkan state, keyed by layout; unchanged). Category
		// order no longer matters for a slot: list order plus cross-pruning
		// on insert makes the last recorded writer win per slot.
		const auto        rebind = [&state](vk::CommandBuffer buffer) { // RECORDER-UNIFY
			for (const auto& bound : state.bound) {
				buffer.bindPipeline(bound.bind_point, bound.pipeline);
			}
			for (const auto& entry : state.descriptor_state) { // RECORDER-UNIFY
				std::visit(
				    [&buffer](const auto& bound) {
					    if constexpr (std::is_same_v<std::decay_t<decltype(bound)>,
					                                 ReplayBindState::Bind>) {
						    buffer.bindDescriptorSets(bound.bind_point, bound.layout, bound.first_set,
						                              static_cast<uint32_t>(bound.sets.size()), bound.sets.data(),
						                              static_cast<uint32_t>(bound.dynamic_offsets.size()),
						                              bound.dynamic_offsets.empty()
						                                  ? nullptr
						                                  : bound.dynamic_offsets.data());
					    } else if constexpr (std::is_same_v<std::decay_t<decltype(bound)>,
					                                        ReplayBindState::PushWrites>) {
						    buffer.pushDescriptorSetKHR(bound.bind_point, bound.layout, bound.first_set,
						                                static_cast<uint32_t>(bound.writes.size()),
						                                bound.writes.data());
					    } else {
						    buffer.pushDescriptorSetWithTemplateKHR(bound.update_template, bound.layout,
						                                            bound.first_set, bound.data.data());
					    }
				    },
				    entry);
			}
			for (const auto& bound : state.push_constants) { // RECORDER-REBIND
				buffer.pushConstants(bound.layout, bound.stages, bound.offset, bound.size,
				                     bound.values.data());
			}
		}; // RECORDER-UNIFY
		// RECORDER-UNIFY: single insertion point for all three categories.
		// Cross-prunes any existing entry (any category) whose slot range
		// is fully inside [first, first+count) at the same bind point;
		// partial overlaps are retained in order (the new entry emits
		// after them, so it wins the overlapped slots). FIFO-evicts the
		// oldest entry while over the unified total cap.
		const auto append_descriptor_state = [&state](vk::PipelineBindPoint bind_point,
		                                              uint32_t first_set, uint32_t slot_count,
		                                              typename ReplayBindState::DescriptorStateEntry entry) { // RECORDER-UNIFY
			auto&              descriptors = state.descriptor_state;
			const uint32_t     last        = first_set + slot_count;
			// PIN-DESIGN: manual erase loop (was remove_if) so each pruned
			// Bind entry unpins its sets before its storage is destroyed.
			// PushWrites/PushTemplate carry no set handle and unpin nothing.
			for (auto it = descriptors.begin(); it != descriptors.end();) { // PIN-DESIGN
				bool covered = false; // PIN-DESIGN
				std::visit(
				    [&covered, bind_point, first_set, last](const auto& bound) {
					    covered = bound.bind_point == bind_point && bound.first_set >= first_set &&
					              bound.first_set + bound.SlotCount() <= last;
				    },
				    *it); // PIN-DESIGN
				if (!covered) { // PIN-DESIGN
					++it; // PIN-DESIGN
					continue; // PIN-DESIGN
				} // PIN-DESIGN
				if (const auto* bind = std::get_if<typename ReplayBindState::Bind>(&*it)) { // PIN-DESIGN
					for (const auto set: bind->sets) UnpinStreamDescriptorSet(set); // PIN-DESIGN: pruned entry releases its record-time pins
				} // PIN-DESIGN
				it = descriptors.erase(it); // PIN-DESIGN
			} // PIN-DESIGN
			descriptors.push_back(std::move(entry));
			while (descriptors.size() > ReplayBindState::MaxTrackedDescriptorState) {
				if (const auto* bind = std::get_if<typename ReplayBindState::Bind>( // PIN-DESIGN
				        &descriptors.front())) { // PIN-DESIGN
					for (const auto set: bind->sets) UnpinStreamDescriptorSet(set); // PIN-DESIGN: evicted entry releases its pins
				} // PIN-DESIGN
				descriptors.erase(descriptors.begin()); // RECORDER-UNIFY: evict oldest
			}
		}; // RECORDER-UNIFY
		while (offset < chunk.used) {
			const auto* record = reinterpret_cast<const Entry*>(chunk.data + offset);
			if (record->kind == RecordKind::BindPipeline) {
				const auto* bind = static_cast<const BindRecord*>(record->Payload());
				if (bind->pipeline != nullptr) {
					if (current == nullptr) {
						current = acquire();
						rebind(current);
					}
					current.bindPipeline(bind->bind_point, bind->pipeline);
					auto found = std::find_if(state.bound.begin(), state.bound.end(), [bind](const auto& bound) {
						return bound.bind_point == bind->bind_point;
					});
					if (found == state.bound.end()) {
						state.bound.push_back({bind->bind_point, bind->pipeline});
					} else {
						found->pipeline = bind->pipeline;
					}
					state.segment_pins.push_back(bind->pipeline);
				}
			} else if (record->kind == RecordKind::TrackBindDescriptorSets) { // RECORDER-REBIND: tracking only; the preceding opaque command already executed the bind on the current buffer
				const auto* bind = static_cast<const BindDescriptorSetsRecord*>(record->Payload());
				if (bind->set_count != 0) {
					EXIT_IF(bind->set_count > 256); // RECORDER-REBIND: generous cap; in-repo callers bind 1 set
					typename ReplayBindState::Bind entry; // RECORDER-UNIFY (was BoundDescriptorSets)
					entry.bind_point = bind->bind_point;
					entry.layout     = bind->layout;
					entry.first_set  = bind->first_set;
					if (bind->sets != nullptr) {
						entry.sets.assign(bind->sets, bind->sets + bind->set_count);
					} else {
						entry.sets.push_back(bind->single_set); // RECORDER-REBIND: updateAndBind/updateWithTemplateAndBind single set, no dynamic offsets
					}
					if (bind->dynamic_offsets != nullptr && bind->dynamic_count != 0) {
						entry.dynamic_offsets.assign(bind->dynamic_offsets,
						                             bind->dynamic_offsets + bind->dynamic_count);
					}
					const uint32_t slot_count = entry.SlotCount(); // RECORDER-UNIFY
					append_descriptor_state(entry.bind_point, entry.first_set, slot_count, std::move(entry)); // RECORDER-UNIFY: cross-prunes fully covered binds/pushes/templates
				}
			} else if (record->kind == RecordKind::TrackPushConstants) { // RECORDER-REBIND
				const auto* push = static_cast<const PushConstantsRecord*>(record->Payload());
				if (push->size != 0) {
					EXIT_IF(push->size > 4096); // RECORDER-REBIND: PushData is 128B; cap is generous
					auto& pushes = state.push_constants;
					if (auto found = std::find_if(pushes.begin(), pushes.end(), [push](const auto& bound) {
					        return bound.layout == push->layout && bound.stages == push->stages &&
					               bound.offset == push->offset && bound.size == push->size;
				        });
					    found != pushes.end()) {
						pushes.erase(found); // RECORDER-REBIND: same key re-push replaces, moves to end below
					}
					typename ReplayBindState::BoundPushConstants entry;
					entry.layout = push->layout;
					entry.stages = push->stages;
					entry.offset = push->offset;
					entry.size   = push->size;
					entry.values.assign(push->values, push->values + push->size);
					pushes.push_back(std::move(entry));
					if (pushes.size() > ReplayBindState::MaxTrackedPushConstants) {
						pushes.erase(pushes.begin()); // RECORDER-REBIND: evict oldest
					}
				}
			} else if (record->kind == RecordKind::TrackPushDescriptorSet) { // RECORDER-REBIND
				const auto* desc = static_cast<const PushDescriptorSetRecord*>(record->Payload());
				if (desc->write_count != 0) {
					EXIT_IF(desc->write_count > 4096); // RECORDER-REBIND
					typename ReplayBindState::PushWrites entry; // RECORDER-UNIFY (was BoundPushDescriptorSet)
					entry.bind_point = desc->bind_point;
					entry.layout     = desc->layout;
					entry.first_set  = desc->set; // RECORDER-UNIFY
					entry.writes.assign(desc->writes, desc->writes + desc->write_count);
					for (const auto& write : entry.writes) {
						if (write.pBufferInfo != nullptr) {
							entry.buffer_infos.insert(entry.buffer_infos.end(), write.pBufferInfo,
							                          write.pBufferInfo + write.descriptorCount);
						}
						if (write.pImageInfo != nullptr) {
							entry.image_infos.insert(entry.image_infos.end(), write.pImageInfo,
							                         write.pImageInfo + write.descriptorCount);
						}
						if (write.pTexelBufferView != nullptr) {
							entry.texel_views.insert(entry.texel_views.end(), write.pTexelBufferView,
							                         write.pTexelBufferView + write.descriptorCount);
						}
					}
					size_t buffer_offset = 0; // RECORDER-REBIND: repoint at owned copies (offsets, not pointers, while filling above)
					size_t image_offset  = 0;
					size_t texel_offset  = 0;
					for (auto& write : entry.writes) {
						if (write.pBufferInfo != nullptr) {
							write.pBufferInfo = write.descriptorCount != 0
							                        ? entry.buffer_infos.data() + buffer_offset
							                        : nullptr;
							buffer_offset += write.descriptorCount;
						}
						if (write.pImageInfo != nullptr) {
							write.pImageInfo = write.descriptorCount != 0
							                       ? entry.image_infos.data() + image_offset
							                       : nullptr;
							image_offset += write.descriptorCount;
						}
						if (write.pTexelBufferView != nullptr) {
							write.pTexelBufferView = write.descriptorCount != 0
							                             ? entry.texel_views.data() + texel_offset
							                             : nullptr;
							texel_offset += write.descriptorCount;
						}
					}
					// RECORDER-UNIFY: the old same-(bind_point,layout,set) replace is subsumed by cross-pruning (same slot fully covered, layout ignored).
					append_descriptor_state(entry.bind_point, entry.first_set, entry.SlotCount(), std::move(entry)); // RECORDER-UNIFY
				}
			} else if (record->kind == RecordKind::TrackPushDescriptorSetWithTemplate) { // RECORDER-REBIND
				const auto* tmpl = static_cast<const PushDescriptorSetWithTemplateRecord*>(record->Payload());
				if (tmpl->size != 0) {
					EXIT_IF(tmpl->size > 32768); // RECORDER-REBIND
					typename ReplayBindState::PushTemplate entry; // RECORDER-UNIFY (was BoundPushDescriptorSetWithTemplate)
					// RECORDER-UNIFY: bind_point stays at the eGraphics default (record/API carry none; template encodes it) -- pruning bookkeeping only.
					entry.update_template = tmpl->update_template;
					entry.layout          = tmpl->layout;
					entry.first_set       = tmpl->set; // RECORDER-UNIFY
					entry.data.assign(tmpl->data, tmpl->data + tmpl->size);
					// RECORDER-UNIFY: old same-(template,layout,set) replace subsumed by cross-pruning at the tracked bind point.
					append_descriptor_state(entry.bind_point, entry.first_set, entry.SlotCount(), std::move(entry));
				}
			} else if (record->kind == RecordKind::Command) {
				if (current == nullptr) {
					current = acquire();
					rebind(current);
				}
				record->fn(current, record->Payload());
			} else {
				current = nullptr;
				special(*record);
			}
			offset += record->size;
		}
	}

	static constexpr size_t RoundUp(size_t size) {
		return (size + Alignment - 1) & ~(Alignment - 1);
	}

	// RECORDER-UNIFY MINOR(b): slop proof for the recording sites in
	// commandRecorder.cpp. Each tracked call Reserves
	// RoundUp(copied_bytes) + 512 and then writes, into the same chunk,
	// one opaque RecordUnchecked (compile-time asserted <= 128 there)
	// plus one Track* RecordSpecial entry. Asserting each track entry
	// (Entry + payload, rounded) <= 512 - 128 = 384 makes opaque+track
	// <= 512 by construction, so the track entry and its chunk-array
	// copies provably stay in the chunk Reserve sized (no NextChunk
	// split between copies and the track entry that points at them).
	static_assert(((sizeof(Entry) + sizeof(BindDescriptorSetsRecord) + 15) & ~size_t{15}) <= 512 - 128); // RECORDER-UNIFY MINOR(b)
	static_assert(((sizeof(Entry) + sizeof(PushConstantsRecord) + 15) & ~size_t{15}) <= 512 - 128); // RECORDER-UNIFY MINOR(b)
	static_assert(((sizeof(Entry) + sizeof(PushDescriptorSetRecord) + 15) & ~size_t{15}) <= 512 - 128); // RECORDER-UNIFY MINOR(b)
	static_assert(((sizeof(Entry) + sizeof(PushDescriptorSetWithTemplateRecord) + 15) & ~size_t{15}) <= 512 - 128); // RECORDER-UNIFY MINOR(b)

private:
	void* Allocate(size_t bytes) {
		bytes = RoundUp(bytes);
		Reserve(bytes);
		auto* result = m_current->data + m_current->used;
		m_current->used += bytes;
		return result;
	}
	void* AllocateArray(size_t bytes) {
		bytes = RoundUp(bytes);
		Reserve(bytes);
		m_current->arrays -= bytes;
		return m_current->data + m_current->arrays;
	}
	void NextChunk(size_t bytes);

	CommandChunkQueue*                  m_output = nullptr;
	std::vector<std::unique_ptr<Chunk>> m_chunks;
	Chunk*                              m_current = nullptr;
	std::vector<std::unique_ptr<Chunk>> m_free;
	uint64_t                            m_commands = 0;
};

class CommandChunkQueue {
public:
	using ChunkPtr = std::unique_ptr<CommandStream::Chunk>;

	CommandChunkQueue(): m_chunks(MaxQueued), m_recycled(MaxRecycled) {}
	~CommandChunkQueue() = default;
	KYTY_CLASS_NO_COPY(CommandChunkQueue);

	void Push(ChunkPtr chunk) { m_chunks.Push(std::move(chunk)); }
	[[nodiscard]] ChunkPtr TakeRecycled() {
		auto chunk = m_recycled.TryPop();
		return chunk ? std::move(*chunk) : nullptr;
	}

	[[nodiscard]] ChunkPtr Pop() {
		auto chunk = m_chunks.Pop();
		return chunk ? std::move(*chunk) : nullptr;
	}
	void Recycle(ChunkPtr chunk);

	void Stop() { m_chunks.Stop(); }

private:
	static constexpr size_t MaxQueued   = 256;
	static constexpr size_t MaxRecycled = 256;

	Common::SpscQueue<ChunkPtr> m_chunks;
	Common::SpscQueue<ChunkPtr> m_recycled;
};

// Lifetime pins for pipelines recorded into a CommandStream by value: a
// handle stays pinned from stream-record until the scheduler has submitted
// the segment that bound it. Pipeline-cache destroy paths that run while a
// stream is unsubmitted (e.g. DrainAbandonedForegroundCompiles destroying a
// duplicate) must skip pinned handles. Class H round 2.
void PinStreamPipeline(vk::Pipeline pipeline);
void UnpinStreamPipeline(vk::Pipeline pipeline);
[[nodiscard]] bool StreamPipelinePinned(vk::Pipeline pipeline);

class CommandRecorder {
public:
	CommandRecorder() = default;
	explicit CommandRecorder(vk::CommandBuffer direct) noexcept: m_direct(direct) {}
	explicit CommandRecorder(CommandStream* stream) noexcept: m_stream(stream) {}

	[[nodiscard]] bool operator==(std::nullptr_t) const noexcept {
		return m_stream == nullptr && m_direct == nullptr;
	}
	[[nodiscard]] vk::CommandBuffer Direct() const {
		EXIT_IF(m_stream != nullptr || m_direct == nullptr);
		return m_direct;
	}
	[[nodiscard]] bool IsDirect() const noexcept { return m_stream == nullptr && m_direct != nullptr; }
	// Stream-aware raw recording for backends that need a real VkCommandBuffer
	// at replay time. The callable must be trivially copyable (stored by value
	// in the stream); in direct mode it runs immediately.
	template <typename F>
	void RecordRaw(F&& function) const {
		if (m_stream != nullptr) {
			m_stream->Record(std::forward<F>(function));
			return;
		}
		function(m_direct);
	}
	[[nodiscard]] const void* Identity() const noexcept {
		return m_stream != nullptr ? static_cast<const void*>(m_stream)
		                           : static_cast<const void*>(static_cast<VkCommandBuffer>(m_direct));
	}

	void pipelineBarrier(vk::PipelineStageFlags src_stages, vk::PipelineStageFlags dst_stages,
	                     vk::DependencyFlags dependency, uint32_t memory_count,
	                     const vk::MemoryBarrier* memory, uint32_t buffer_count,
	                     const vk::BufferMemoryBarrier* buffers, uint32_t image_count,
	                     const vk::ImageMemoryBarrier* images) const;
	void pipelineBarrier2(const vk::DependencyInfo& dependency) const;
	void pipelineBarrier2(const vk::DependencyInfo* dependency) const {
		pipelineBarrier2(*dependency);
	}
	[[nodiscard]] static uint64_t RecordedBarriers() noexcept;

	void bindPipeline(vk::PipelineBindPoint bind_point, vk::Pipeline pipeline) const {
		if (m_stream == nullptr) {
			m_direct.bindPipeline(bind_point, pipeline);
			return;
		}
		// Never record a null bind (RADV dereferences the null pipeline at
		// the next draw); the e41784254f bind-site guards should already
		// have skipped the draw, this keeps unguarded callers safe too.
		if (pipeline == nullptr) {
			return;
		}
		// BUILD-FIX-1: pin-before-record order preserved for segment tracking.
		// Under -fno-exceptions (kyty_gpu) a RecordSpecial allocation failure
		// is process-fatal (std::terminate/bad_alloc handler), so no pin-leak
		// window exists to clean up -- the LIFETIME-FIX4 R2 catch was dead
		// code and uncompilable here. Success path is unchanged.
		PinStreamPipeline(pipeline); // BUILD-FIX-1
		auto* record       = m_stream->RecordSpecial<CommandStream::BindRecord>( // BUILD-FIX-1
		    CommandStream::RecordKind::BindPipeline); // BUILD-FIX-1
		record->pipeline   = pipeline; // BUILD-FIX-1
		record->bind_point = bind_point; // BUILD-FIX-1
	}
	void bindDescriptorSets(vk::PipelineBindPoint bind_point, vk::PipelineLayout layout,
	                        uint32_t first_set, uint32_t set_count,
	                        const vk::DescriptorSet* sets, uint32_t dynamic_count,
	                        const uint32_t* dynamic_offsets) const;
	void pushDescriptorSetKHR(vk::PipelineBindPoint bind_point, vk::PipelineLayout layout,
	                          uint32_t set, uint32_t write_count,
	                          const vk::WriteDescriptorSet* writes) const;
	void pushDescriptorSetKHR(vk::PipelineBindPoint bind_point, vk::PipelineLayout layout,
	                          uint32_t set, vk::ArrayProxy<const vk::WriteDescriptorSet> const& writes) const {
		pushDescriptorSetKHR(bind_point, layout, set, writes.size(), writes.data());
	}
	void updateAndBindDescriptorSet(vk::Device device, vk::PipelineBindPoint bind_point, vk::PipelineLayout layout,
	                                uint32_t first_set, vk::DescriptorSet set, uint32_t write_count,
	                                const vk::WriteDescriptorSet* writes) const;
	void updateWithTemplateAndBindDescriptorSet(vk::Device device, vk::DescriptorUpdateTemplate update_template,
	                                            vk::PipelineBindPoint bind_point, vk::PipelineLayout layout,
	                                            uint32_t first_set, vk::DescriptorSet set, const void* data,
	                                            size_t size) const;
	void pushConstants(vk::PipelineLayout layout, vk::ShaderStageFlags stages, uint32_t offset,
	                   uint32_t size, const void* values) const;
	void pushDescriptorSetWithTemplateKHR(vk::DescriptorUpdateTemplate update_template,
	                                      vk::PipelineLayout layout, uint32_t set, const void* data,
	                                      size_t size) const;

	void beginRendering(const vk::RenderingInfo& rendering) const;
	void beginRendering(const vk::RenderingInfo* rendering) const { beginRendering(*rendering); }
	void endRendering() const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Pass);
		if (m_stream == nullptr) {
			m_direct.endRendering();
			return;
		}
		m_stream->Record([](vk::CommandBuffer c) { c.endRendering(); });
	}

	void setCheckpointNV(uintptr_t token) const {
		const auto* marker = reinterpret_cast<const void*>(token);
		if (m_stream == nullptr) {
			m_direct.setCheckpointNV(marker);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setCheckpointNV(marker); });
	}

	void writeBufferMarkerAMD(vk::PipelineStageFlagBits stage, vk::Buffer buffer, vk::DeviceSize offset, uint32_t marker) const {
		if (m_stream == nullptr) {
			m_direct.writeBufferMarkerAMD(stage, buffer, offset, marker);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.writeBufferMarkerAMD(stage, buffer, offset, marker); });
	}

	void writeTimestamp(vk::QueryPool pool, uint32_t query) const {
		if (m_stream == nullptr) {
			m_direct.writeTimestamp(vk::PipelineStageFlagBits::eComputeShader, pool, query);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.writeTimestamp(vk::PipelineStageFlagBits::eComputeShader, pool, query); });
	}

	void beginQuery(vk::QueryPool pool, uint32_t query, vk::QueryControlFlags flags) const {
		if (m_stream == nullptr) {
			m_direct.beginQuery(pool, query, flags);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.beginQuery(pool, query, flags); });
	}
	void endQuery(vk::QueryPool pool, uint32_t query) const {
		if (m_stream == nullptr) {
			m_direct.endQuery(pool, query);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.endQuery(pool, query); });
	}

	void copyQueryPoolResults(vk::QueryPool pool, uint32_t first, uint32_t count, vk::Buffer buffer,
	                          vk::DeviceSize offset, vk::DeviceSize stride,
	                          vk::QueryResultFlags flags) const {
		if (m_stream == nullptr) {
			m_direct.copyQueryPoolResults(pool, first, count, buffer, offset, stride, flags);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) {
			c.copyQueryPoolResults(pool, first, count, buffer, offset, stride, flags);
		});
	}

	void dispatch(uint32_t x, uint32_t y, uint32_t z) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Dispatch);
		if (m_stream == nullptr) {
			m_direct.dispatch(x, y, z);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.dispatch(x, y, z); });
	}
	void clearAttachments(uint32_t attachment_count, const vk::ClearAttachment* attachments,
	                      uint32_t rect_count, const vk::ClearRect* rects) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Copy);
		if (m_stream == nullptr) {
			m_direct.clearAttachments(attachment_count, attachments, rect_count, rects);
			return;
		}
		m_stream->Reserve(CommandStream::RoundUp(sizeof(vk::ClearAttachment) * attachment_count) +
		                  CommandStream::RoundUp(sizeof(vk::ClearRect) * rect_count) + 128);
		const auto* attachments_copy = m_stream->Copy(attachments, attachment_count);
		const auto* rects_copy       = m_stream->Copy(rects, rect_count);
		m_stream->Record([=](vk::CommandBuffer c) {
			c.clearAttachments(attachment_count, attachments_copy, rect_count, rects_copy);
		});
	}
	void beginConditionalRenderingEXT(const vk::ConditionalRenderingBeginInfoEXT* info) const {
		if (m_stream == nullptr) {
			m_direct.beginConditionalRenderingEXT(info);
			return;
		}
		const auto copy = *info;
		m_stream->Record([=](vk::CommandBuffer c) { c.beginConditionalRenderingEXT(&copy); });
	}
	void endConditionalRenderingEXT() const {
		if (m_stream == nullptr) {
			m_direct.endConditionalRenderingEXT();
			return;
		}
		m_stream->Record([](vk::CommandBuffer c) { c.endConditionalRenderingEXT(); });
	}
	void dispatchBase(uint32_t base_x, uint32_t base_y, uint32_t base_z, uint32_t x, uint32_t y,
	                  uint32_t z) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Dispatch);
		if (m_stream == nullptr) {
			m_direct.dispatchBase(base_x, base_y, base_z, x, y, z);
			return;
		}
		m_stream->Record(
		    [=](vk::CommandBuffer c) { c.dispatchBase(base_x, base_y, base_z, x, y, z); });
	}
	void dispatchIndirect(vk::Buffer buffer, vk::DeviceSize offset) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Dispatch);
		if (m_stream == nullptr) {
			m_direct.dispatchIndirect(buffer, offset);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.dispatchIndirect(buffer, offset); });
	}
	void draw(uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
	          uint32_t first_instance) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Draw);
		if (m_stream == nullptr) {
			m_direct.draw(vertex_count, instance_count, first_vertex, first_instance);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) {
			c.draw(vertex_count, instance_count, first_vertex, first_instance);
		});
	}
	void drawIndexed(uint32_t index_count, uint32_t instance_count, uint32_t first_index,
	                 int32_t vertex_offset, uint32_t first_instance) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Draw);
		if (m_stream == nullptr) {
			m_direct.drawIndexed(index_count, instance_count, first_index, vertex_offset,
			                     first_instance);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) {
			c.drawIndexed(index_count, instance_count, first_index, vertex_offset, first_instance);
		});
	}
	void drawIndirect(vk::Buffer buffer, vk::DeviceSize offset, uint32_t draw_count,
	                  uint32_t stride) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Draw);
		if (m_stream == nullptr) {
			m_direct.drawIndirect(buffer, offset, draw_count, stride);
			return;
		}
		m_stream->Record(
		    [=](vk::CommandBuffer c) { c.drawIndirect(buffer, offset, draw_count, stride); });
	}
	void drawIndexedIndirect(vk::Buffer buffer, vk::DeviceSize offset, uint32_t draw_count,
	                         uint32_t stride) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Draw);
		if (m_stream == nullptr) {
			m_direct.drawIndexedIndirect(buffer, offset, draw_count, stride);
			return;
		}
		m_stream->Record(
		    [=](vk::CommandBuffer c) { c.drawIndexedIndirect(buffer, offset, draw_count, stride); });
	}
	void drawIndirectCount(vk::Buffer buffer, vk::DeviceSize offset, vk::Buffer count_buffer,
	                       vk::DeviceSize count_offset, uint32_t max_draw_count,
	                       uint32_t stride) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Draw);
		if (m_stream == nullptr) {
			m_direct.drawIndirectCount(buffer, offset, count_buffer, count_offset, max_draw_count,
			                           stride);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) {
			c.drawIndirectCount(buffer, offset, count_buffer, count_offset, max_draw_count, stride);
		});
	}
	void drawIndexedIndirectCount(vk::Buffer buffer, vk::DeviceSize offset,
	                              vk::Buffer count_buffer, vk::DeviceSize count_offset,
	                              uint32_t max_draw_count, uint32_t stride) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Draw);
		if (m_stream == nullptr) {
			m_direct.drawIndexedIndirectCount(buffer, offset, count_buffer, count_offset,
			                                  max_draw_count, stride);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) {
			c.drawIndexedIndirectCount(buffer, offset, count_buffer, count_offset, max_draw_count,
			                           stride);
		});
	}
	void drawMeshTasksEXT(uint32_t x, uint32_t y, uint32_t z) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Draw);
		if (m_stream == nullptr) {
			m_direct.drawMeshTasksEXT(x, y, z);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.drawMeshTasksEXT(x, y, z); });
	}

	void bindVertexBuffers2(uint32_t first, uint32_t count, const vk::Buffer* buffers,
	                        const vk::DeviceSize* offsets, const vk::DeviceSize* sizes,
	                        const vk::DeviceSize* strides) const;
	void bindIndexBuffer(vk::Buffer buffer, vk::DeviceSize offset, vk::IndexType type) const {
		if (m_stream == nullptr) {
			m_direct.bindIndexBuffer(buffer, offset, type);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.bindIndexBuffer(buffer, offset, type); });
	}

	void copyBuffer(vk::Buffer source, vk::Buffer destination, uint32_t count,
	                const vk::BufferCopy* regions) const;
	void copyImage(vk::Image source, vk::ImageLayout source_layout, vk::Image destination,
	               vk::ImageLayout destination_layout, uint32_t count,
	               const vk::ImageCopy* regions) const;
	void copyImage(vk::Image source, vk::ImageLayout source_layout, vk::Image destination,
	               vk::ImageLayout destination_layout,
	               vk::ArrayProxy<const vk::ImageCopy> const& regions) const {
		copyImage(source, source_layout, destination, destination_layout, regions.size(),
		          regions.data());
	}
	void resolveImage(vk::Image source, vk::ImageLayout source_layout, vk::Image destination,
	                  vk::ImageLayout destination_layout, uint32_t count,
	                  const vk::ImageResolve* regions) const;
	void resolveImage(vk::Image source, vk::ImageLayout source_layout, vk::Image destination,
	                  vk::ImageLayout destination_layout,
	                  vk::ArrayProxy<const vk::ImageResolve> const& regions) const {
		resolveImage(source, source_layout, destination, destination_layout, regions.size(),
		             regions.data());
	}
	void blitImage(vk::Image source, vk::ImageLayout source_layout, vk::Image destination,
	               vk::ImageLayout destination_layout, uint32_t count,
	               const vk::ImageBlit* regions, vk::Filter filter) const;
	void copyImageToBuffer(vk::Image source, vk::ImageLayout source_layout,
	                       vk::Buffer destination, uint32_t count,
	                       const vk::BufferImageCopy* regions) const;
	void copyImageToBuffer(vk::Image source, vk::ImageLayout source_layout,
	                       vk::Buffer                                      destination,
	                       vk::ArrayProxy<const vk::BufferImageCopy> const& regions) const {
		copyImageToBuffer(source, source_layout, destination, regions.size(), regions.data());
	}
	void copyBufferToImage(vk::Buffer source, vk::Image destination,
	                       vk::ImageLayout destination_layout, uint32_t count,
	                       const vk::BufferImageCopy* regions) const;
	void copyBufferToImage(vk::Buffer source, vk::Image destination,
	                       vk::ImageLayout                                  destination_layout,
	                       vk::ArrayProxy<const vk::BufferImageCopy> const& regions) const {
		copyBufferToImage(source, destination, destination_layout, regions.size(), regions.data());
	}
	template <typename F>
	void Custom(F&& function) const {
		if (m_stream == nullptr) {
			function(m_direct);
			return;
		}
		m_stream->Record(std::forward<F>(function));
	}
	template <typename T>
	[[nodiscard]] const T* CopyArray(const T* source, size_t count) const {
		return m_stream == nullptr ? source : m_stream->Copy(source, count);
	}
	void fillBuffer(vk::Buffer buffer, vk::DeviceSize offset, vk::DeviceSize size,
	                uint32_t value) const {
		const StampAfter stamp_after(*this, Common::FrameProfile::GpuOp::Copy);
		if (m_stream == nullptr) {
			m_direct.fillBuffer(buffer, offset, size, value);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.fillBuffer(buffer, offset, size, value); });
	}
	void clearColorImage(vk::Image image, vk::ImageLayout layout, const vk::ClearColorValue* color,
	                     uint32_t range_count, const vk::ImageSubresourceRange* ranges) const;
	void clearDepthStencilImage(vk::Image image, vk::ImageLayout layout,
	                            const vk::ClearDepthStencilValue* value, uint32_t range_count,
	                            const vk::ImageSubresourceRange* ranges) const;
	void clearColorImage(vk::Image image, vk::ImageLayout layout, const vk::ClearColorValue& color,
	                     const vk::ImageSubresourceRange& range) const {
		clearColorImage(image, layout, &color, 1, &range);
	}
	void clearDepthStencilImage(vk::Image image, vk::ImageLayout layout,
	                            const vk::ClearDepthStencilValue& value,
	                            const vk::ImageSubresourceRange& range) const {
		clearDepthStencilImage(image, layout, &value, 1, &range);
	}

	void setViewport(uint32_t first, uint32_t count, const vk::Viewport* viewports) const;
	void setScissor(uint32_t first, uint32_t count, const vk::Rect2D* scissors) const;
	void setViewportWithCount(uint32_t count, const vk::Viewport* viewports) const;
	void setScissorWithCount(uint32_t count, const vk::Rect2D* scissors) const;
	void setLineWidth(float width) const {
		if (m_stream == nullptr) {
			m_direct.setLineWidth(width);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setLineWidth(width); });
	}
	void setBlendConstants(const float constants[4]) const {
		if (m_stream == nullptr) {
			m_direct.setBlendConstants(constants);
			return;
		}
		struct Values {
			float v[4];
		};
		Values values {};
		std::memcpy(values.v, constants, sizeof(values.v));
		m_stream->Record([=](vk::CommandBuffer c) { c.setBlendConstants(values.v); });
	}
	void setDepthTestEnable(vk::Bool32 enable) const {
		if (m_stream == nullptr) {
			m_direct.setDepthTestEnable(enable);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setDepthTestEnable(enable); });
	}
	void setDepthWriteEnable(vk::Bool32 enable) const {
		if (m_stream == nullptr) {
			m_direct.setDepthWriteEnable(enable);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setDepthWriteEnable(enable); });
	}
	void setDepthCompareOp(vk::CompareOp op) const {
		if (m_stream == nullptr) {
			m_direct.setDepthCompareOp(op);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setDepthCompareOp(op); });
	}
	void setDepthBiasEnable(vk::Bool32 enable) const {
		if (m_stream == nullptr) {
			m_direct.setDepthBiasEnable(enable);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setDepthBiasEnable(enable); });
	}
	void setDepthBias(float constant, float clamp, float slope) const {
		if (m_stream == nullptr) {
			m_direct.setDepthBias(constant, clamp, slope);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setDepthBias(constant, clamp, slope); });
	}
	void setCullMode(vk::CullModeFlags mode) const {
		if (m_stream == nullptr) {
			m_direct.setCullMode(mode);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setCullMode(mode); });
	}
	void setFrontFace(vk::FrontFace face) const {
		if (m_stream == nullptr) {
			m_direct.setFrontFace(face);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setFrontFace(face); });
	}
	void setDepthBoundsTestEnable(vk::Bool32 enable) const {
		if (m_stream == nullptr) {
			m_direct.setDepthBoundsTestEnable(enable);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setDepthBoundsTestEnable(enable); });
	}
	void setDepthBounds(float min_bounds, float max_bounds) const {
		if (m_stream == nullptr) {
			m_direct.setDepthBounds(min_bounds, max_bounds);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setDepthBounds(min_bounds, max_bounds); });
	}
	void setStencilTestEnable(vk::Bool32 enable) const {
		if (m_stream == nullptr) {
			m_direct.setStencilTestEnable(enable);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setStencilTestEnable(enable); });
	}
	void setStencilOp(vk::StencilFaceFlags faces, vk::StencilOp fail, vk::StencilOp pass,
	                  vk::StencilOp depth_fail, vk::CompareOp compare) const {
		if (m_stream == nullptr) {
			m_direct.setStencilOp(faces, fail, pass, depth_fail, compare);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) {
			c.setStencilOp(faces, fail, pass, depth_fail, compare);
		});
	}
	void setStencilCompareMask(vk::StencilFaceFlags faces, uint32_t mask) const {
		if (m_stream == nullptr) {
			m_direct.setStencilCompareMask(faces, mask);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setStencilCompareMask(faces, mask); });
	}
	void setStencilWriteMask(vk::StencilFaceFlags faces, uint32_t mask) const {
		if (m_stream == nullptr) {
			m_direct.setStencilWriteMask(faces, mask);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setStencilWriteMask(faces, mask); });
	}
	void setStencilReference(vk::StencilFaceFlags faces, uint32_t reference) const {
		if (m_stream == nullptr) {
			m_direct.setStencilReference(faces, reference);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setStencilReference(faces, reference); });
	}
	void setAttachmentFeedbackLoopEnableEXT(vk::ImageAspectFlags aspects) const {
		if (m_stream == nullptr) {
			m_direct.setAttachmentFeedbackLoopEnableEXT(aspects);
			return;
		}
		m_stream->Record(
		    [=](vk::CommandBuffer c) { c.setAttachmentFeedbackLoopEnableEXT(aspects); });
	}
	void setDepthClipEnableEXT(vk::Bool32 enable) const {
		if (m_stream == nullptr) {
			m_direct.setDepthClipEnableEXT(enable);
			return;
		}
		m_stream->Record([=](vk::CommandBuffer c) { c.setDepthClipEnableEXT(enable); });
	}

private:
	class StampAfter {
	public:
		StampAfter(const CommandRecorder& recorder, Common::FrameProfile::GpuOp op) noexcept: m_recorder(recorder), m_op(op) {}
		~StampAfter() {
			if (Common::FrameProfile::GpuOps()) [[unlikely]] m_recorder.StampGpu(m_op);
		}
		StampAfter(const StampAfter&)            = delete;
		StampAfter& operator=(const StampAfter&) = delete;

	private:
		const CommandRecorder&      m_recorder;
		Common::FrameProfile::GpuOp m_op;
	};

	void StampGpu(Common::FrameProfile::GpuOp op) const;

	vk::CommandBuffer m_direct = nullptr;
	CommandStream*    m_stream = nullptr;
};

}

#endif
