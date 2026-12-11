#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BUFFERCACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BUFFERCACHE_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/threadSafety.h"
#include "graphics/host_gpu/memoryTracker.h"
#include "graphics/host_gpu/rangeSet.h"
#include "graphics/host_gpu/renderer/cache/faultManager.h"
#include "graphics/host_gpu/renderer/cache/guestHostView.h"
#include "graphics/host_gpu/renderer/cache/guestMirror.h"
#include "graphics/host_gpu/renderer/cache/gpuWriteEpochs.h"
#include "graphics/host_gpu/renderer/cache/mirrorEviction.h"
#include "graphics/host_gpu/renderer/cache/readbackPublication.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"

#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Libs::Graphics {

struct GraphicContext;
class CommandScheduler;
class CommandRecorder;
class TextureCache;
class RenderContext;
class GuestMirror;
struct SubmitInfo;

enum class HackMark : uint32_t {
	LoopGuard,
	Count,
};

enum class ObtainFrom : uint8_t {
	Any,
	Mirror,
};

enum class BdaWriteTracking : uint8_t { Unknown, PageBitmap, ExplicitRanges };

enum class HeapWriteSource : uint8_t { Immediate, Shader };

class BufferCache {
public:
	static constexpr uint32_t CACHING_PAGEBITS  = 14;
	static constexpr uint64_t CACHING_PAGESIZE  = uint64_t {1} << CACHING_PAGEBITS;
	static constexpr uint64_t CACHING_NUMPAGES  = (LOWER_ADDRESS_SIZE + LibKernel::Memory::kExtendedMemorySize) >> CACHING_PAGEBITS;
	static constexpr uint32_t MIRROR_BLOCK_BITS = GuestMirror::MinBlockBits;
	static constexpr uint64_t MIRROR_BLOCK_SIZE = uint64_t {1} << MIRROR_BLOCK_BITS;
	static constexpr uint64_t MIRROR_BITMAP_SIZE = (LOWER_ADDRESS_SIZE + LibKernel::Memory::kExtendedMemorySize) / MIRROR_BLOCK_SIZE / 8;
	static constexpr uint64_t RT_CONTEXT_OFFSET = 3 * sizeof(uint64_t);
	static constexpr uint64_t HOST_TABLE_OFFSET = 8 * sizeof(uint64_t);
	static constexpr uint64_t HOST_ACCESS_OFFSET = HOST_TABLE_OFFSET + sizeof(uint64_t);
	// Segment metadata lives in the 176 free bytes between the metadata words (0..79) and the
	// residency bitmap (256..). The config word packs (segment_count << 32) | slots_per_segment_bits.
	static constexpr uint64_t SEGMENT_CONFIG_OFFSET = HOST_ACCESS_OFFSET + sizeof(uint64_t);
	static constexpr uint64_t SEGMENT_BASE_OFFSET = SEGMENT_CONFIG_OFFSET + sizeof(uint64_t);
	static constexpr uint32_t MaxStorageSegments = GuestMirror::MaxSegments;
	static_assert(SEGMENT_CONFIG_OFFSET == 80 && SEGMENT_BASE_OFFSET == 88);
	static constexpr uint64_t RESIDENCY_OFFSET = 256;
	static_assert(SEGMENT_BASE_OFFSET + MaxStorageSegments * sizeof(uint64_t) <= RESIDENCY_OFFSET);
	static constexpr uint32_t RESIDENCY_BLOCKS = 16;
	static constexpr uint64_t RESIDENCY_SIZE = MIRROR_BITMAP_SIZE * 8 / RESIDENCY_BLOCKS * sizeof(uint32_t);
	static_assert(GuestMirror::LargestSize / GuestMirror::WindowSize <= (UINT32_MAX >> RESIDENCY_BLOCKS));
	static constexpr uint64_t FAULT_BITMAP_OFFSET = RESIDENCY_OFFSET + RESIDENCY_SIZE;
	static constexpr uint64_t USE_BITMAP_OFFSET = FAULT_BITMAP_OFFSET + MIRROR_BITMAP_SIZE;
	static constexpr uint64_t WRITE_BITMAP_OFFSET = USE_BITMAP_OFFSET + MIRROR_BITMAP_SIZE;
	static constexpr uint64_t HACK_MARKS_OFFSET = WRITE_BITMAP_OFFSET + CACHING_NUMPAGES / 8;
	static constexpr uint32_t HACK_MARK_ENTRIES   = 256;
	static constexpr uint32_t HACK_MARK_DWORDS    = 16;
	static constexpr uint32_t HACK_MARK_COUNTS    = 4;
	static constexpr uint32_t HACK_MARK_GUEST_RAYS = HACK_MARK_COUNTS + static_cast<uint32_t>(HackMark::Count);
	static constexpr uint64_t HACK_MARKS_SIZE     = uint64_t {HACK_MARK_ENTRIES} * HACK_MARK_DWORDS * 4;
	static constexpr uint64_t RT_STATS_OFFSET     = HACK_MARKS_OFFSET + HACK_MARKS_SIZE;
	static constexpr uint64_t FAULT_BUFFER_SIZE = RT_STATS_OFFSET + sizeof(uint32_t);
	static constexpr uint64_t GUEST_END = LibKernel::Memory::kExtendedMemoryBase + LibKernel::Memory::kExtendedMemorySize;
	static constexpr uint32_t HACK_MARK_ORACLE_RETURNED   = HACK_MARK_GUEST_RAYS + 1;
	static constexpr uint32_t HACK_MARK_ORACLE_RAYS       = HACK_MARK_GUEST_RAYS + 2;
	static constexpr uint32_t HACK_MARK_ORACLE_CANDIDATES = HACK_MARK_GUEST_RAYS + 3;
	static constexpr uint32_t HACK_MARK_ORACLE_ROUNDS     = HACK_MARK_GUEST_RAYS + 4;
	static constexpr uint32_t HACK_MARK_ORACLE_WAVES      = HACK_MARK_GUEST_RAYS + 5;
	static_assert(HACK_MARK_ORACLE_WAVES < HACK_MARK_DWORDS);

	static constexpr uint32_t USE_SCAN_PERIOD = 256;

	static constexpr uint32_t HackMarkEntry(uint64_t shader_hash) {
		return (static_cast<uint32_t>(shader_hash) ^ static_cast<uint32_t>(shader_hash >> 32u)) %
		       HACK_MARK_ENTRIES;
	}

	static constexpr uint64_t GuestOffset(uint64_t address) {
		return address < LibKernel::Memory::kExtendedMemoryBase ? address : address - LibKernel::Memory::kExtendedMemoryBase + LOWER_ADDRESS_SIZE;
	}

	static constexpr uint64_t GuestAddress(uint64_t offset) {
		return offset < LOWER_ADDRESS_SIZE
		           ? offset
		           : offset - LOWER_ADDRESS_SIZE + LibKernel::Memory::kExtendedMemoryBase;
	}

	BufferCache(GraphicContext& graphics, CommandScheduler& scheduler, PageManager& page_manager,
	            TextureCache& texture_cache, RenderContext* resources = nullptr);
	~BufferCache();
	KYTY_CLASS_NO_COPY(BufferCache);

	void                   ReleaseWindowBlocks(std::span<const uint64_t> windows);
	// Evicts the requested blocks of resident windows and clears their residency bits so a failed mirror admission
	// can reuse their slots. Called by GuestMirror::MapWindows through its Reclaimer hook.
	[[nodiscard]] bool     ReclaimMirrorWindows(std::span<const uint64_t> windows);
	void                   InvalidateMemory(uint64_t vaddr, uint64_t size, bool guest_fault = false);
	void                   InvalidateMemoryForWrite(uint64_t vaddr, uint64_t size);
	[[nodiscard]] uint64_t RegistrationEpoch() const { return m_registration_epoch.load(std::memory_order_acquire); }
	[[nodiscard]] uint64_t RegionRegistrationEpoch(uint64_t vaddr) const {
		const auto region = vaddr / TRACKER_REGION_SIZE;
		return region < TRACKER_ADDRESS_SIZE / TRACKER_REGION_SIZE ? m_region_registrations[region].load(std::memory_order_acquire)
		                                                           : 0;
	}
	[[nodiscard]] bool DeferredProtectionPending(uint64_t vaddr) const { return m_memory_tracker.DeferredProtectionPending(vaddr); }
	enum class WriteFaultOwner : uint8_t { CommandBuffer, CommandSegment, GpuNeighbor, Buffer, Other };
	WriteFaultOwner        InvalidateFaultedPage(uint64_t vaddr);
	static void            CountWriteFault(WriteFaultOwner owner, bool image);
	void NoteCommandBuffer(uint64_t vaddr, uint64_t size) {
		if (size != 0 && GuestRange {vaddr, size}.Valid()) {
			m_memory_tracker.MarkCommandBlocks(vaddr, size);
		}
	}
	void NoteCommandSegment(uint64_t vaddr, uint64_t size) {
		if (size != 0 && GuestRange {vaddr, size}.Valid()) {
			m_memory_tracker.MarkSegmentBlocks(vaddr, size);
		}
	}
	void ForgetCommandBuffers(uint64_t vaddr, uint64_t size) {
		if (size != 0 && GuestRange {vaddr, size}.Valid()) {
			m_memory_tracker.ForgetCommandBlocks(vaddr, size);
		}
	}
	bool                   DropFreedRange(uint64_t vaddr, uint64_t size);
	void                   InvalidateUnlessGpuModified(uint64_t vaddr, uint64_t size) noexcept;
	void                   InvalidateUnlessGpuModified(uint64_t vaddr, uint64_t size,
	                                                   std::vector<std::pair<uint64_t, uint64_t>>& gpu_pages) noexcept;
	void                   ReadMemory(uint64_t vaddr, uint64_t size, bool is_write = false,
	                                  bool guest_fault = false);
	static void            LogReadbackSummary();
	static void            LogWriteBlockSummary();
	static void            NoteStagedCommandProcessorRead();
	void CacheFaultedMemory(uint64_t vaddr, uint64_t size);
	void RequestDeviceRange(uint64_t vaddr, uint64_t size, uint64_t* newly_requested = nullptr);
	uint64_t RequestUnimportedRanges(const RangeSet& mapped, uint64_t mapping_epoch, bool measure_expansion);
	void RequestUnimportedRange(uint64_t vaddr, uint64_t size);
	[[nodiscard]] uint64_t ImportGeneration();
	void ImportGuestMemory(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool GuestMemoryImported(uint64_t vaddr, uint64_t size) const { return m_host_view->Overlaps(vaddr, size); }
	void ForgetGuestMemory(uint64_t vaddr, uint64_t size);
	void EnsureRangeContents(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool InMirror(const Buffer* buffer) const noexcept {
		return buffer != nullptr && IsStorage(buffer);
	}
	[[nodiscard]] std::pair<uint64_t, uint64_t> OwnedRun(uint64_t vaddr, uint64_t size, uint64_t low, uint64_t high) const;
	[[nodiscard]] std::pair<Buffer*, uint64_t> ObtainRange(uint64_t vaddr, uint64_t size, bool is_written,
	                                                       bool       is_texel_buffer = false,
	                                                       ObtainFrom from            = ObtainFrom::Any,
	                                                       HeapWriteSource writer = HeapWriteSource::Immediate);
	[[nodiscard]] std::pair<Buffer*, uint64_t> ObtainRangeWithProvenWrites(uint64_t vaddr, uint64_t size,
	                                                                       std::span<const GuestRange> writes);
	[[nodiscard]] std::pair<Buffer*, uint64_t> ObtainReach(uint64_t vaddr, uint64_t size, GuestRange reach, bool is_written,
	                                                       bool is_texel_buffer, std::span<const GuestRange> writes);
	bool PrepareDeviceAddressRead(uint64_t vaddr, uint64_t size);
	// Non-blocking capture source for a guest range.  Returns null when the range
	// is not resident in the mirror (unbound block, missing segment, or a range
	// that spans segments), so capture reports it missing instead of reading
	// undefined sparse-buffer memory.
	[[nodiscard]] std::pair<Buffer*, uint64_t> CaptureBufferRange(uint64_t vaddr,
	                                                              uint64_t size) const noexcept;
	[[nodiscard]] StreamBuffer&                GetUtilityBuffer(MemoryUsage usage) noexcept {
		switch (usage) {
			case MemoryUsage::Upload: return m_staging_buffer;
			case MemoryUsage::Stream: return m_stream_buffer;
			case MemoryUsage::Download: return m_download_buffer;
			case MemoryUsage::DeviceLocal: return m_device_buffer;
		}
		EXIT("BufferCache: invalid utility-buffer usage\n");
	}
	[[nodiscard]] const Buffer* GetGdsBuffer() const noexcept { return &m_gds_buffer; }
	[[nodiscard]] const Buffer& GetNullBuffer() const noexcept { return m_null_buffer; }
	[[nodiscard]] Buffer* GetFaultBuffer() noexcept { return m_fault_manager.GetFaultBuffer(); }
	[[nodiscard]] std::pair<Buffer*, uint64_t> ObtainRangeForImage(uint64_t vaddr, uint64_t size);
	void StreamGuestData(uint8_t* destination, uint64_t vaddr, uint64_t size);
	[[nodiscard]] std::optional<uint64_t> StreamGuestRange(uint64_t vaddr, uint64_t size);
	[[nodiscard]] std::optional<uint64_t> FindStreamCopy(uint64_t vaddr, uint64_t size);
	void NoteStreamCopy(uint64_t vaddr, uint64_t size, uint64_t offset);
	void SetStreamInPlace(bool in_place) noexcept { m_stream_in_place = in_place; }
	[[nodiscard]] std::pair<Buffer*, uint64_t> UploadHeapData(
	    uint64_t size, const std::function<void(uint8_t*, uint64_t)>& write);
	[[nodiscard]] std::pair<Buffer*, uint64_t> StreamUpload(const void* data, uint64_t size, uint64_t alignment);
	[[nodiscard]] vk::DeviceAddress TableUpload(const void* data, uint64_t size);
	void FillBuffer(uint64_t vaddr, uint64_t size, uint32_t value, bool is_gds);
	// RAGE-native backend: the bookkeeping prefix of FillBuffer (GPU-write
	// epoch + zero-value meta clear) for ranges filled by a native dispatch
	// instead of FillBuffer itself. Caller must still do the device-side
	// fill, partial-copy/meta-fill accounting, exactly as FillBuffer does.
	void NoteNativeFillWrite(uint64_t vaddr, uint64_t size, uint32_t value);
	// CPU-path prefix of FillBuffer (invalidations + host-copy drain) for
	// ranges the native backend fills on-device instead of by host memset.
	// Caller records the device fill and finishes with the GPU-path
	// ApplyPartialBufferCopy + NoteMetaFill(value, false) accounting.
	void BeginNativeFillCpuPath(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool ReplicateBuffer(uint64_t destination, uint64_t count, uint64_t source,
	                                   uint64_t pattern);
	void CopyBuffer(uint64_t dst_vaddr, uint64_t src_vaddr, uint64_t size, bool dst_gds,
	                bool src_gds);
	void ScheduleCopyFeedback(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsRegionRegistered(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool HasGpuDirtyBytes(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool HasTrackedGpuDirtyBytes(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsRegionTrackedGpuModified(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool NeverGpuWritten(uint64_t vaddr, uint64_t size) const noexcept;
	[[nodiscard]] bool NoGpuBytesNow(uint64_t vaddr, uint64_t size) const noexcept;
	struct ReadbackBulkStore {
		uint64_t begin;
		uint64_t size;
	};
	static ReadbackBulkStore ExchangeReadbackBulkStore(ReadbackBulkStore store) noexcept;
	static void NoteReplayedRead();
	static void NoteReplayedWrite();
	static void NoteReplayedCompletion();
	static void NoteReplayedEarly(uint64_t count);
	void        ApplyReplayedWrite(uint64_t vaddr, uint64_t size);
	void        ApplyReplayedWritesBatch(std::span<const std::pair<uint64_t, uint64_t>> ranges);
	static void AllowReplayAfterReadback(uint8_t load_size) noexcept;
	static bool TakeReplayAfterReadback(uint64_t* begin, uint64_t* end, const uint8_t** copied) noexcept;
	static void NoteReplayAfterReadback(bool replayed) noexcept;
	void        WaitReadbackRelease();
	[[nodiscard]] bool WriteAroundGpuWrites(uint64_t vaddr, const void* data, uint64_t size, bool write_backing = true);
	[[nodiscard]] bool WriteGpuLabel(uint64_t address, const void* data, uint64_t size);
	[[nodiscard]] bool MayBeGpuModified(uint64_t vaddr, uint64_t size) const {
		return m_memory_tracker.MayBeGpuModified(vaddr, size);
	}
	[[nodiscard]] bool IsRegionCpuModified(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsRegionGpuModified(uint64_t vaddr, uint64_t size);
	void               MarkColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys);
	[[nodiscard]] bool IsColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) const;
	[[nodiscard]] StreamBuffer& GetTableUploadBuffer();
	void               PrepareFaultBuffer(bool may_write = false);
	void               PrepareBdaFaultBuffer(bool may_write);
	void               ProcessFaultBuffer();
	// Any unexpired refault-ring entries (cheap gate for inline fault drains).
	[[nodiscard]] bool HasRefaultedBlocks() const;
	// Registers a watch range; returns true when newly added (false on exact
	// dedupe). Total watches are capped (64, FIFO eviction of the oldest).
	bool               AddBufferWatch(uint64_t address, uint64_t size, const char* tag);
	[[nodiscard]] bool HasBufferWatch() const noexcept { return m_has_buffer_watch.load(std::memory_order_relaxed); }
	[[nodiscard]] bool WatchIntersects(uint64_t address, uint64_t size) const;
	[[nodiscard]] bool DownloadMemorySync(uint64_t vaddr, uint64_t size);
	// F1 arbitration pre-check: does [vaddr,size) intersect the authoritative
	// GPU-modified set? (Dual-dirty overlap with a pending CPU upload is the
	// only case where download-before-upload matters.)
	[[nodiscard]] bool HasAuthoritativeGpuModified(uint64_t vaddr, uint64_t size);
	// FB3C-P1: newest committed write tick (m_write_ticks) over the parts of
	// [vaddr,size) currently in the authoritative GPU-modified set; 0 when no
	// such part carries a committed tick (never written, pending-only, or
	// tick-unknown). Read-only query for freshness-positive dep release
	// (DispatchIndirectThreads); pending (uncommitted) writes deliberately
	// do not count -- CommitWriteTicks stamps them at operation end.
	[[nodiscard]] uint64_t LatestAuthoritativeGpuWriteTick(uint64_t vaddr, uint64_t size); // FB3C-P1
	// FB3C-P2: newest EXECUTION-PROVEN write tick over the parts of
	// [vaddr,size) currently in the authoritative GPU-modified set; 0 when
	// no such part carries a proven tick. Mirrors the query above but reads
	// the separate m_proven_write_ticks domain, which is fed ONLY by
	// GPU execution-proven paths (FB3C-P7: feeds (a)/(b)/(c) below; feed
	// (d) uploads stamp the SEPARATE m_proven_upload_ticks domain and are
	// merged by this query below only when include_uploads is true): (a) the ProcessWriteBuffer wrapper's page
	// registration (write-bitmap drain: a hardware-witnessed shader store),
	// (b) RegisterProvenGpuWrites (fence-wait completed), and
	// (c) PROVEN-BY-EXEC NoteProvenWrite (renderCompute.cpp stamps written
	// bound-buffer ranges at each dispatch's SUCCESS tail, after the guest
	// dispatch is recorded: bind alone never stamps), and
	// (d) PROVEN-BY-EXEC2 host->device UPLOADS (NoteProvenUploads, called
	// from RecordUpload/RecordUploadBatch/TakeOrderedCopies AFTER the
	// upload copies are recorded into the stream): CPU-built contents
	// (e.g. segment templates no GPU dispatch ever writes) get the same
	// "contents were written before a later consumer reads" evidence, but
	// in the FB3C-P7 separate m_proven_upload_ticks domain (never in
	// m_proven_write_ticks), so a GPU-only query cannot observe them.
	// It is deliberately
	// NOT fed by the ObtainRange bind path (ObtainSynchronizedRange marks
	// ranges written at bind time), PrepareShaderBda/NoteHeapShaderWrites
	// bind windows, or NoteGpuWrites generally (all of which manufacture
	// "written" evidence for ranges this dispatch merely bound -- the
	// FB3C-P1 bind-manufacture BLOCKER).
	// Tradeoff updated (PROVEN-BY-EXEC): SSBO producers no longer rely on
	// the write bitmap -- feed (c) stamps their written bound ranges at
	// record time, so run 6801's never-fired proven arm now populates for
	// legitimately dispatched producers. Remaining gap: producers whose
	// writes are BDA-qword only (no written bound range to stamp) still
	// yield NO proven evidence from feed (c); feed (a) covers those only
	// when the write bitmap is armed. While the skipped-producer registry
	// is armed the freshness gate blocks such consumers (escape:
	// KYTY_FB3C_FRESHNESS_RELEASE=0 restores legacy drift release). If a
	// legitimately-dispatched producer shows this, the 6799-style logs
	// would show repeated [fb3c-freshness] blocked lines for the same
	// consumer VA after the producer dispatch -- that pattern, not a
	// silent wedge, is the detection signal. Visibility caveat (mirrors
	// P1): evidence counts only where the range is also in
	// m_gpu_modified_ranges; bitmap pages enter that set via the wrapper's
	// NoteGpuWrites except resident+CPU-dirty subranges (pre-existing
	// NoteGpuWrites marking rule), and RegisterProvenGpuWrites adds its
	// range unconditionally. PROVEN-BY-EXEC2 upload evidence (feed (d))
	// is the ONE exception: it counts where the range is in
	// m_proven_upload_ranges instead (see LatestProvenGpuWriteTick in
	// bufferCache.cpp for why uploaded ranges are deliberately NOT Added
	// to m_gpu_modified_ranges and why tracker CPU-dirty cannot serve as
	// the visibility set).
	// FB3C-P6 include_uploads=false (GPU-only query); FB3C-P7 domain
	// separation (supersedes the P6 visibility-set exclusion over a shared
	// tick domain, which could not separate provenance): GPU ticks live in
	// m_proven_write_ticks fed by (a)/(b)/(c) only and are read over
	// m_gpu_modified_ranges; upload ticks live in the separate
	// m_proven_upload_ticks fed by (d) NoteProvenUploads only and are read
	// over m_proven_upload_ranges. include_uploads=false returns the GPU
	// tick alone, so CPU-uploaded contents (e.g. a CPU-built fb3c SRT
	// directory template uploaded at bind) cannot supply evidence even
	// when the range is also in m_gpu_modified_ranges (P6 shared-domain
	// leak); include_uploads=true (default) returns max(gpu, upload),
	// preserving all pre-P6 callers (incl. the DispatchIndirect FB3C-P5
	// site and non-fb3c threads consumers). Tradeoff (accepted for the
	// fb3c SRT evidence range only): a legitimately CPU-only producer of
	// that range false-blocks while the FB3C-P6 armed latch is live; escape
	// is KYTY_FB3C_FRESHNESS_RELEASE=0 (legacy).
	[[nodiscard]] uint64_t LatestProvenGpuWriteTick(uint64_t vaddr, uint64_t size, bool include_uploads = true); // FB3C-P2; FB3C-P6 GPU-only variant; FB3C-P7 split tick domains
	// F5: drain the fault buffer at most once per scheduler tick.
	void               DrainFaultsOncePerTick();
	// F3-extended (P4): drain the fault buffer before a span sync when any
	// span intersects the refault ring. Spans are [begin, end) pairs, as in
	// SynchronizeBuffersInSpans. Returns true when a drain was issued.
	[[nodiscard]] bool DrainFaultsIfRefaultedInSpans(
	    std::span<const std::pair<uint64_t, uint64_t>> spans);
	bool               ProcessHackMarks() { return m_fault_manager.ProcessHackMarkBuffer(); }
	bool               ProcessUseBuffer(bool before_eviction = false);
	void ProcessWriteBuffer(FaultManager::PagesHandler&& handler);
	void NoteGpuWrites(uint64_t vaddr, uint64_t size, HeapWriteSource writer = HeapWriteSource::Immediate);
	// COMPARE-FIX4: register an exact range the caller has PROVEN the device
	// already wrote (fence-wait completed for the tick carrying the guest
	// dispatch) into the authoritative GPU-modified set. NoteGpuWrites alone
	// misses resident+requested+CPU-dirty subranges (tracker marking is
	// unless-CPU-dirty), so the remainder is Added unconditionally here --
	// the ObtainSynchronizedRange bind-path precedent. Invalid/empty ranges
	// are dropped silently (never EXIT): compare helpers must degrade to
	// compare-failed, not abort. Caller owns the proof; this seam performs
	// no waiting and must never be called for unexecuted ranges.
	// FB3C-P2: also stamps m_proven_write_ticks for the exact range at the
	// registration-time CurrentTick (post-fence; see bufferCache.cpp).
	void RegisterProvenGpuWrites(uint64_t vaddr, uint64_t size); // COMPARE-FIX4; FB3C-P2 proven-tick feed (b)
	// PROVEN-BY-EXEC: stamp the proven domain ONLY (feed (c) above) at
	// m_scheduler.CurrentTick() for [vaddr,size), under
	// m_readback_state_mutex -- a mirror of RegisterProvenGpuWrites'
	// proven Assign WITHOUT its NoteGpuWrites/authoritative-Add: callers
	// (renderCompute.cpp dispatch SUCCESS tails; renderThin.cpp
	// CommitThinDispatch tail, PROVEN-BY-EXEC2) stamp written ranges
	// already bound by RebindBuffers/the thin bind in the same op,
	// and the bind path already entered written ranges (or their
	// reach/proven-writes subranges on subrange-Add paths) into
	// m_gpu_modified_ranges, which is the set LatestProvenGpuWriteTick
	// intersects -- visibility is intersection-based, so a proven Assign
	// alone is visible exactly on the entered subranges (fail-safe
	// underclaim outside them; PROVEN-BY-EXEC-REVIEW MINOR-2). The caller
	// owns the execution proof (dispatch recorded, gates passed); this
	// seam performs no waiting and must never be called for dispatches
	// that were skipped/blocked/clamped-only. Invalid/empty ranges are
	// dropped silently (never EXIT), matching RegisterProvenGpuWrites.
	void NoteProvenWrite(uint64_t vaddr, uint64_t size); // PROVEN-BY-EXEC; FB3C-P2 proven-tick feed (c)
	// PROVEN-BY-EXEC2 upload feed (d); FB3C-P7: stamp the SEPARATE upload
	// proven domain (m_proven_upload_ticks, never m_proven_write_ticks) AND
	// the dedicated m_proven_upload_ranges visibility set for host->device
	// upload copies (flat mirror dstOffsets, split at mirror segment
	// boundaries) -- called ONLY after the copies are recorded into the
	// stream (RecordUpload non-batch branch, RecordUploadBatch flush,
	// TakeOrderedCopies direct groups), never when copies are merely
	// collected (NoteUpload) or queued into a pending batch. Deliberately
	// does NOT Add to m_gpu_modified_ranges (see LatestProvenGpuWriteTick).
	void NoteProvenUploads(std::span<const vk::BufferCopy> copies); // PROVEN-BY-EXEC2; FB3C-P2 proven-tick feed (d)
	template <typename Func>
	void ConsumeCpuWrites(CpuWriteConsumer consumer, uint64_t vaddr, uint64_t size, Func&& func) {
		m_memory_tracker.ConsumeCpuWrites(consumer, vaddr, size, std::forward<Func>(func));
	}
	template <typename Func>
	void ConsumeReleasedRanges(Func&& func) {
		m_released_ranges.ForEach(func);
		m_released_ranges.Clear();
		m_record_released = true;
	}
	void WatchHeapTables(std::span<const std::pair<uint64_t, uint64_t>> tables) {
		m_heap_tables.Clear();
		if (tables.empty()) m_heap_shader_writes.Clear();
		for (const auto& [base, size]: tables) {
			if (size != 0) m_heap_tables.Add(base, size);
		}
	}
	void NoteHeapTransfer(uint64_t vaddr, uint64_t size, HeapWriteSource writer = HeapWriteSource::Immediate) {
		if (!m_heap_tables.Empty() && size != 0) {
			m_heap_tables.ForEachInRange(vaddr, size, [&](uint64_t begin, uint64_t end) {
				auto& ranges = writer == HeapWriteSource::Shader ? m_heap_shader_writes : m_heap_table_writes;
				ranges.Add(begin, end - begin);
			});
		}
	}
	void NoteHeapShaderWrites() {
		m_heap_tables.ForEach([&](uint64_t begin, uint64_t end) { m_heap_shader_writes.Add(begin, end - begin); });
	}
	// BDA-AUDIT: register an exact shader BDA/DMA-window write range in the
	// authoritative GPU-modified set, pending write ticks, tracker, epochs and
	// heap-shader writes (all via NoteGpuWrites, whose NoteWrite re-notes the
	// heap transfer). Invalid/empty ranges are dropped, never EXITed here.
	void NoteBdaWriteRange(uint64_t vaddr, uint64_t size) {
		if (size != 0 && GuestRange {vaddr, size}.Valid()) {
			NoteGpuWrites(vaddr, size, HeapWriteSource::Shader);
		}
	}
	void NoteHeapShaderWrites(uint64_t vaddr, uint64_t size) {
		NoteHeapTransfer(vaddr, size, HeapWriteSource::Shader);
		// BDA-AUDIT: bounded ranged callers are exact shader-write windows
		// (PrepareShaderBda track_writes, HLE refit/BLAS) whose ranges
		// previously entered only the heap sets -- with ExplicitRanges
		// tracking no write-bitmap drain ever registers them, so download-
		// on-evict/F1 arbitration/give-back all treated the bytes as clean.
		// Register them authoritatively too. The bound matches the DMA
		// reach cap (SynchronizeDmaReach MaxBufferBytes, 256 MiB): the
		// self-sized caller passes a ~4 GiB sentinel span and keeps the
		// heap-only note (see report hook S2).
		if (size != 0 && size <= (uint64_t {256} << 20u)) {
			NoteBdaWriteRange(vaddr, size);
		}
	}
	void BeginHeapDraw() {
		if (m_heap_shader_writes.Empty()) return;
		m_heap_shader_writes.ForEach([&](uint64_t begin, uint64_t end) { m_heap_table_writes.Add(begin, end - begin); });
		m_heap_shader_writes.Clear();
	}
	using HeapTableBytes = std::function<void(uint64_t, std::span<const uint8_t>)>;
	void UploadHeapTable(uint64_t vaddr, uint64_t size, const HeapTableBytes& uploaded);
	[[nodiscard]] bool RequestHeapTable(uint64_t vaddr, uint64_t size);
	void FinishHostCopies();
	template <typename Func>
	void TakeHeapTableWrites(Func&& func) {
		if (m_heap_table_writes.Empty()) return;
		m_heap_table_writes.ForEach(func);
		m_heap_table_writes.Clear();
	}
	void               SynchronizeBuffersInRange(uint64_t vaddr, uint64_t size);
	void SynchronizeBuffersInRanges(const RangeSet& ranges, bool all);
	void ForceSynchronization(uint64_t vaddr, uint64_t size);
	void SynchronizeBuffersInSpans(std::span<const std::pair<uint64_t, uint64_t>> spans);
	struct SetRegions {
		std::vector<std::pair<uint64_t, uint64_t>> regions;
		uint32_t                                   pass = 0;
		std::vector<uint64_t>                      covered;
		std::vector<RegionBits>                    covered_pages;
		uint64_t                                   version = UINT64_MAX;
	};
	void SynchronizeBuffersInSet(const RangeSet& set, SetRegions& regions);
	void AddToSet(RangeSet& set, SetRegions& regions, uint64_t address, uint64_t size);
	void FlushUploadBatch();
	bool ScatterUploadBatch(const CommandRecorder& native);
	[[nodiscard]] uint64_t RegisterEpoch() const { return m_register_epoch; }
	[[nodiscard]] bool HasKeptPages() const noexcept { return m_kept_pages; }
	[[nodiscard]] uint64_t GpuWriteGeneration() const noexcept { return m_gpu_write_epochs.Generation(); }
	[[nodiscard]] uint64_t DeviceAddressWriteEpoch() const noexcept { return m_device_address_epoch.load(std::memory_order_acquire); } // PENDING-LOCK4
	[[nodiscard]] bool GpuUnwrittenSince(uint64_t epoch, uint64_t vaddr, uint64_t size) const noexcept {
		return m_gpu_write_epochs.UnwrittenSince(epoch, vaddr, size) || NeverGpuWritten(vaddr, size);
	}
	template <typename Fn>
	[[nodiscard]] bool ForEachGpuWriteSince(uint64_t epoch, Fn&& fn) const noexcept {
		return m_gpu_write_epochs.ForEachWriteSince(epoch, std::forward<Fn>(fn));
	}
	[[nodiscard]] uint64_t CpuDirtyEpoch(uint64_t vaddr, uint64_t size) const {
		uint64_t epoch = 0;
		for (auto index = vaddr / TRACKER_REGION_SIZE; index * TRACKER_REGION_SIZE < vaddr + size;
		     index++) {
			epoch += m_memory_tracker.RegionCpuDirtyEpoch(index);
		}
		return epoch;
	}
	[[nodiscard]] uint64_t CpuModificationEpoch(uint64_t vaddr, uint64_t size) const {
		if (size == 0 || !GuestRange {vaddr, size}.Valid()) return 0;
		constexpr uint64_t MaxRegions = 64;
		const uint64_t     first      = vaddr / TRACKER_REGION_SIZE;
		const uint64_t     last       = (vaddr + size - 1) / TRACKER_REGION_SIZE;
		if (last - first >= MaxRegions) return 0;
		uint64_t sum = 0;
		for (uint64_t region = first; region <= last; ++region) {
			const uint64_t begin = std::max(vaddr, region * TRACKER_REGION_SIZE);
			const uint64_t end   = std::min(vaddr + size, (region + 1) * TRACKER_REGION_SIZE);
			const uint64_t epoch = m_memory_tracker.CpuModificationEpoch(begin, end - begin);
			if (epoch == 0) return 0;
			sum += epoch;
		}
		return sum;
	}
	void NoteHostWrite(uint64_t vaddr, uint64_t size) { m_memory_tracker.NoteHostWrite(vaddr, size); }
	[[nodiscard]] bool IsRegionCpuDirty(uint64_t vaddr, uint64_t size) { return m_memory_tracker.IsRegionCpuModified(vaddr, size); }
	void               RunGarbageCollector();
	void               PaceGuestMirror();
	void CommitWriteTicks();
	void NoteWaitLabel(uint64_t address, uint32_t bytes, uint64_t tick);
	void MaterializeWaitLabels(uint64_t address, uint64_t bytes);
	void CompareWaitLabel(uint64_t address, uint32_t bytes, uint64_t reference, uint64_t mask, uint32_t function,
	                      Buffer& result);
	[[nodiscard]] bool TryReadMirroredGpuWrites(uint64_t vaddr, void* data, uint64_t size);
	struct DeviceRelease {
		GuestMirror::TeardownStats   mirror;
		GuestHostView::TeardownStats imports;
	};
	[[nodiscard]] DeviceRelease ReleaseDeviceMemory();
	[[nodiscard]] GuestMirror* GetGuestMirror() noexcept { return m_guest_mirror.get(); }
	[[nodiscard]] const GuestHostView* GetGuestHostView() const noexcept { return m_host_view.get(); }
	void BeginIndirectWrites() noexcept { m_indirect_writes_pending.fetch_add(1, std::memory_order_acq_rel); }
	void EndIndirectWrites() noexcept { m_indirect_writes_pending.fetch_sub(1, std::memory_order_acq_rel); }
	void NoteDeviceAddressUse(BdaWriteTracking tracking = BdaWriteTracking::Unknown) noexcept {
		if (tracking != BdaWriteTracking::ExplicitRanges) NoteHeapShaderWrites();
		{ // PENDING-LOCK3: pending+epoch under m_readback_state_mutex (same
		  // state CommitWriteTicks stamps); leaf-only hold, no callbacks or
		  // waits inside, and NoteHeapShaderWrites stays outside the lock.
			std::lock_guard readback_lock(m_readback_state_mutex);
			m_device_address_pending = true;
			m_device_address_epoch.fetch_add(1, std::memory_order_acq_rel); // PENDING-LOCK4
		}
	}

private:
	void MaterializePendingLabels(uint64_t address, uint64_t bytes);
	friend struct BufferCacheTestAccess;
	friend struct CaptureReadbackBufferCacheTestAccess;
	friend struct UploadBatchFlushTestAccess;
	friend struct MirrorWindowsTestAccess;
	friend struct VramBudgetTestAccess;
	friend struct IndirectDispatchTestAccess;
	friend class TextureCache;

	[[nodiscard]] std::pair<Buffer*, uint64_t> ObtainSynchronizedRange(uint64_t vaddr, uint64_t size, bool is_written,
	                                                                   bool       is_texel_buffer,
	                                                                   ObtainFrom from = ObtainFrom::Any,
	                                                                   HeapWriteSource writer = HeapWriteSource::Immediate);
	void                   RequestRange(uint64_t vaddr, uint64_t size, uint64_t* newly_requested = nullptr);
	// P4-extended core: ranges are (address, bytes) unless end_exclusive.
	[[nodiscard]] bool     DrainFaultsIfRefaulted(
	        std::span<const std::pair<uint64_t, uint64_t>> ranges, bool end_exclusive);
	// P3 (F4 minimum): after RequestRange, settle a spoiled/starved bind by
	// relieving and re-requesting with bounded retries; never silently
	// return an unbound offset.
	void                   EnsureRangeBoundAfterRequest(uint64_t vaddr, uint64_t size);
	// P6 repair: residency bits whose encoded slot no longer matches the
	// window translation (move/drop/FreeWindow divergence) are cleared and
	// re-promoted so the next sync re-uploads guest backing.
	void                   RepairStaleResidencySlots(uint64_t vaddr, uint64_t size);
	void                   SetResident(uint64_t begin, uint64_t end, bool resident);
	void                   NoteBlockRegions(uint64_t begin, uint64_t end, bool insert);
	[[nodiscard]] bool     Holds(uint64_t vaddr, uint64_t size) const noexcept { return m_guest_mirror->Owned(vaddr, size); }
	// Segment-aware storage access. Offsets handed to copy/fill/descriptor code are offsets inside
	// the segment's VkBuffer; the vectors of vk::BufferCopy still carry flat mirror offsets and are
	// split by StorageCopyGroups() when a copy is issued.
	[[nodiscard]] bool                            IsStorage(const Buffer* buffer) const noexcept;
	[[nodiscard]] uint32_t                        StorageSegmentCount() const noexcept;
	[[nodiscard]] std::pair<Buffer*, uint64_t>    StorageRange(uint64_t vaddr) const noexcept;
	void                                          CopyRangeSplit(CommandBuffer& command, uint64_t src_vaddr, Buffer& src,
	                                                            uint64_t src_offset, uint64_t dst_vaddr, Buffer& dst,
	                                                            uint64_t dst_offset, uint64_t size);
	[[nodiscard]] uint64_t                        FlatOffset(uint64_t vaddr) const noexcept {
		return m_guest_mirror->Offset(vaddr);
	}
	[[nodiscard]] uint64_t FlatGuestAddress(uint64_t offset) const noexcept { return m_guest_mirror->Address(offset); }
	[[nodiscard]] uint64_t Frame() const noexcept;
	void                   EvictOldBlocks();
	void                   EvictBlocks(const GuestMirror::Runs& runs, bool age_eviction = false);
	void                   ForgetBlocks(const GuestMirror::Runs& runs, bool age_eviction = false);
	// BROKER-S2: destroy-site notification to the RenderContext-owned
	// production broker stack, resolved lazily through the existing
	// m_resources wiring point (RenderContext::GetNativeBroker(),
	// renderContext.h:103) -- no snapshot member is cached, because
	// RenderContext declares m_native_broker AFTER m_buffer_cache
	// (renderContext.h:230 vs :233), so the stack is destroyed BEFORE
	// this BufferCache; a cached raw pointer would dangle in that
	// window, while the lazy read is only ever reached from live
	// RenderContext operation (never from ~BufferCache) and is a plain
	// read of a stack assigned once in the RenderContext ctor.
	// Notifications therefore stop at broker destruction by
	// construction: ~BufferCache/ReleaseDeviceMemory never notify.
	// Null/invalid stack (fallback renderer, non-ANYPS5_KYTY build,
	// m_resources==nullptr in tests) is a zero-cost no-op.
	void                   NotifyBrokerRangeDestroyed(uint64_t vaddr, uint64_t size);
	void                   RelieveGuestMirror();
	uint64_t               GiveBackColdBlocks(uint64_t bytes, const char* reason);
	uint64_t               GiveBackBlocks(uint64_t bytes, uint32_t older_than, const char* what, const char* reason);
	[[nodiscard]] bool     AdmitMirrorGrowth(uint64_t vaddr, uint64_t size);
	void                   CheckMirrorRange(uint64_t vaddr, uint64_t size) noexcept;
	void                   CheckMirrorCopies(std::span<const vk::BufferCopy> copies) noexcept;
	WriteFaultOwner InvalidateGuestWriteFault(uint64_t vaddr);
	[[nodiscard]] bool MayMarkAhead() const noexcept;

	void DiscardGpuWrites(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool NoImageStartsAt(uint64_t vaddr) const noexcept;
	[[nodiscard]] bool SynchronizeRange(uint64_t vaddr, uint64_t size, bool is_written, bool is_texel_buffer);
	void RecordUploadBatch();
	[[nodiscard]] bool FlushAndSubmitUploadBatch();
	void UploadAndRecordCopies(std::vector<vk::BufferCopy>& copies, uint64_t total_size, uint64_t max_chunk = 0);
	[[nodiscard]] vk::Buffer UploadCopies(std::vector<vk::BufferCopy>& copies, uint64_t total_size);
	void                     TakeOrderedCopies(std::vector<vk::BufferCopy>& copies, uint64_t& total_size);
	void                     NotePromotion(uint64_t begin, uint64_t end);
	[[nodiscard]] bool       IsResident(uint64_t vaddr) const noexcept;
	void RecordUpload(std::span<const vk::BufferCopy> copies, vk::Buffer source);
	void SynchronizeRanges(std::span<const std::pair<uint64_t, uint64_t>> ranges);
	[[nodiscard]] bool SynchronizeRangeFromImage(uint64_t vaddr, uint64_t size);
	struct ReadbackTrace;
	struct ReadbackCopyBytes {
		uint64_t requested = 0;
		uint64_t read_ahead = 0;
		uint64_t followers = 0;
		uint64_t bulk_store = 0;
	};
	void AccumulateReadbackCopies(ReadbackCopyBytes& bytes, uint64_t address, uint64_t size,
	                              uint64_t decoded_load_bytes, std::span<const vk::BufferCopy> copies,
	                              bool follower, ReadbackBulkStore bulk_store = {0, 0}) const;
	void RecordReadbackTraceState(ReadbackTrace& trace, uint64_t address, uint64_t size);
	struct InFlightReadback;
	template <bool async>
	[[nodiscard]] bool DownloadMemory(uint64_t vaddr, uint64_t size, ReadbackTrace* trace = nullptr,
	                                  const InFlightReadback* reserve_inflight = nullptr);
	void               ForgetColorMetadataChecks(uint64_t vaddr, uint64_t size);
	[[nodiscard]] uint64_t ReadAheadSize(uint64_t vaddr, uint64_t size) const;
	void ReadMemoryAsync(uint64_t vaddr, uint64_t size, bool is_write, bool guest_fault);
	void ReadMemoryAsyncTimed(uint64_t vaddr, uint64_t size, bool is_write, bool guest_fault, bool command_processor);
	[[nodiscard]] uint64_t InFlightReadbackTick(uint64_t begin, uint64_t end) const;
	[[nodiscard]] uint64_t FindInFlightReadback(uint64_t begin, uint64_t end,
	                                            std::vector<ReadbackPublication::Ticket>& publications) const;
	void ReleaseReadback(uint64_t vaddr, uint64_t size, uint64_t pages_begin, uint64_t pages_end,
	                     uint64_t tick, bool is_write);
	struct CopyFeedback;
	std::unique_ptr<CopyFeedback> m_copy_feedback;
	size_t                        m_copy_feedback_entries = 0;
	void                          InvalidateCopyFeedback(uint64_t vaddr, uint64_t size) noexcept;
	[[nodiscard]] bool TryReadCopyFeedback(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool TryGuestReadFromFeedback(uint64_t vaddr, uint64_t size, bool is_write);
	uint64_t m_protect_jobs = 0;
	[[nodiscard]] bool DownloadOnReadbackQueue(std::span<const vk::BufferCopy> copies, uint64_t total_size);
	void CollectDownloadCopies(uint64_t vaddr, uint64_t size, std::vector<vk::BufferCopy>& copies,
	                           uint64_t& total_size, const InFlightReadback* reserve_inflight = nullptr);
	struct ReadbackQueueRead;
	[[nodiscard]] bool StartReadbackQueueRead(uint64_t vaddr, uint64_t size, uint64_t pages_begin,
	                                          uint64_t pages_end, ReadbackQueueRead& read, bool followers);
	struct GuestReadPage {
		uint64_t page = 0;
		uint64_t read = 0;
	};
	static constexpr size_t   MaxGuestReadPages     = 512;
	static constexpr uint64_t GuestReadPageLifetime = 16384;
	std::vector<GuestReadPage> m_guest_read_pages;
	uint64_t                   m_guest_reads = 0;
	void                       NoteGuestReadPages(uint64_t pages_begin, uint64_t pages_end);
	void FinishReadbackQueueRead(ReadbackQueueRead& read, ReadbackTrace* trace, uint64_t fault, uint8_t load_size);
	void WaitReadbackQueueCopies();
	void DrainHostCopies();
	void WriteStreamLabel(uint64_t address, const void* data, uint64_t size);
	void WriteWaitLabel(uint64_t address, uint32_t value);
	void InvalidateGpuOrderedLabels(uint64_t vaddr, uint64_t size);
	void NoteWrite(uint64_t vaddr, uint64_t size, HeapWriteSource writer = HeapWriteSource::Immediate) {
		InvalidateGpuOrderedLabels(vaddr, size);
		if (!m_wait_labels.empty()) {
			m_wait_labels.erase(m_wait_labels.lower_bound(vaddr & ~uint64_t {3}),
			                    m_wait_labels.lower_bound(vaddr + size));
		}
		if (m_trace_writers && size != 0) {
			std::lock_guard lock(m_readback_state_mutex);
			auto& [shader, immediate] = *m_trace_writers;
			const bool from_shader = writer == HeapWriteSource::Shader;
			(from_shader ? immediate : shader).Subtract(vaddr, size);
			(from_shader ? shader : immediate).Add(vaddr, size);
		}
		if (m_copy_feedback_entries != 0) InvalidateCopyFeedback(vaddr, size);
		NoteHeapTransfer(vaddr, size, writer);
		{ // PENDING-LOCK: m_pending_writes is read under m_readback_state_mutex by the readback paths.
			std::lock_guard readback_lock(m_readback_state_mutex);
			if (m_pending_writes.empty() || m_pending_writes.back() != std::pair {vaddr, size}) {
				m_pending_writes.emplace_back(vaddr, size);
			}
		}
	}

	class WriteTicks {
	public:
		void Assign(uint64_t begin, uint64_t end, uint64_t tick);
		[[nodiscard]] uint64_t Latest(uint64_t begin, uint64_t end) const;

	private:
		struct Range {
			uint64_t end  = 0;
			uint64_t tick = 0;
		};
		std::map<uint64_t, Range> m_ranges;
		struct Recent {
			uint64_t begin = 0;
			uint64_t end   = 0;
			uint64_t tick  = 0;
		};
		std::array<Recent, 256> m_recent {};
	};
	GraphicContext&                                   m_graphics;
	CommandScheduler&                                 m_scheduler;
	RenderContext*                                    m_resources = nullptr;
	std::atomic<uint64_t>                             m_registration_epoch {1};
	std::unique_ptr<std::atomic<uint64_t>[]> m_region_registrations =
	    std::make_unique<std::atomic<uint64_t>[]>(TRACKER_ADDRESS_SIZE / TRACKER_REGION_SIZE);
	FaultManager                                      m_fault_manager;
	Buffer                                            m_gds_buffer;
	std::vector<uint32_t>                             m_residency_words;
	Buffer                                            m_null_buffer;
	mutable std::mutex                                m_readback_state_mutex;
	RangeSet                                          m_gpu_modified_ranges;
	// PROVEN-BY-EXEC2: uploaded ranges carrying proven evidence (feed (d)).
	// Visibility-only set for LatestProvenGpuWriteTick: NO other consumer
	// reads it (F1 arbitration, eviction/download, give-back all key off
	// m_gpu_modified_ranges alone), so upload evidence cannot perturb
	// download-before-upload or eviction. Guarded by
	// m_readback_state_mutex like m_proven_write_ticks. Entries are not
	// subtracted on download/evict (proven ticks are never cleared either);
	// the freshness gate's tick window bounds staleness. FB3C-P7: its tick
	// domain is the separate m_proven_upload_ticks (paired below).
	RangeSet                                          m_proven_upload_ranges; // PROVEN-BY-EXEC2
	std::map<uint64_t, uint64_t> m_wait_labels;
	struct TraceWriters {
		RangeSet shader;
		RangeSet immediate;
	};
	std::unique_ptr<TraceWriters>                     m_trace_writers;
	struct DirtyPageMask {
		uint64_t                 page = UINT64_MAX;
		std::array<uint64_t, 64> bits {};
	};
	std::array<DirtyPageMask, 128> m_dirty_masks {};
	void NoteGpuModifiedChange(uint64_t vaddr, uint64_t size, bool dirty);
	struct GpuLineSlot {
		std::atomic<uint64_t> page {0};
		std::atomic<uint64_t> current {0};
		std::atomic<uint64_t> full_lines {0};
		std::atomic<uint64_t> ever {0};
	};
	struct GpuDwordSlot {
		std::atomic<uint64_t>                 seq {0};
		std::atomic<uint64_t>                 page {0};
		std::array<std::atomic<uint64_t>, 16> dwords {};
	};
	struct GpuLineRange {
		std::atomic<uint64_t> begin {0};
		std::atomic<uint64_t> end {0};
	};
	static constexpr size_t                       GpuLineSlots   = size_t {1} << 20u;
	static constexpr size_t                       GpuLineProbes  = 16;
	static constexpr size_t                       GpuDwordSlots  = size_t {1} << 14u;
	static constexpr size_t                       GpuDwordWays   = 8;
	static constexpr size_t                       GpuLineRanges  = 64;
	std::unique_ptr<GpuLineSlot[]>                m_gpu_line_slots  = std::make_unique<GpuLineSlot[]>(GpuLineSlots);
	std::unique_ptr<GpuDwordSlot[]>               m_gpu_dword_slots = std::make_unique<GpuDwordSlot[]>(GpuDwordSlots);
	std::array<GpuLineRange, GpuLineRanges>       m_gpu_line_current_ranges {};
	std::array<GpuLineRange, GpuLineRanges>       m_gpu_line_ever_ranges {};
	std::atomic<bool>                             m_gpu_line_overflow {false};
	std::atomic<uint32_t>                         m_indirect_writes_pending {0};
	static constexpr size_t                       GpuLineMemo = 8;
	std::array<GpuLineRange, GpuLineMemo>         m_gpu_line_memo {};
	size_t                                        m_gpu_line_memo_next = 0;
	[[nodiscard]] GpuDwordSlot*                   FindGpuDwordSlot(uint64_t page) noexcept;
	[[nodiscard]] GpuDwordSlot*                   FindOrCreateGpuDwordSlot(uint64_t page) noexcept;
	void                                          ReleaseGpuDwordSlot(GpuDwordSlot& slot) noexcept;
	[[nodiscard]] bool                            NoteGpuLinePages(uint64_t vaddr, uint64_t size, bool mark_ever,
	                                                               bool set_overflow) noexcept;
	[[nodiscard]] bool                            TryNoteCurrentGpuLines(uint64_t vaddr, uint64_t size) noexcept;
	void                                          ApplyKeptGpuLinePage(GpuLineSlot& slot, uint64_t page,
	                                                                   uint64_t kept_lines, uint64_t kept_full) noexcept;
	void                                          RefreshGpuLineSlot(GpuLineSlot& slot, uint64_t page) noexcept;
	void NoteGpuLines(uint64_t vaddr, uint64_t size) noexcept;
	void ApplyPendingReplayedWrites();
	void ForgetCurrentGpuLines(uint64_t vaddr, uint64_t size) noexcept;
	void UnmarkGpuModified(uint64_t vaddr, uint64_t size);
	void HandOverGpuToCpu(uint64_t cpu_vaddr, uint64_t cpu_size, uint64_t gpu_begin, uint64_t gpu_end);
	void UnmarkPagesWithoutGpuBytes(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool GpuLinesClean(uint64_t vaddr, uint64_t size, bool ever) const noexcept;
	std::array<RangeSet, 16>                          m_checked_color_metadata;
	RangeSet                                          m_released_ranges;
	bool                                              m_record_released = false;
	RangeSet                                          m_heap_tables;
	RangeSet                                          m_heap_table_writes;
	RangeSet                                          m_heap_shader_writes;
	std::vector<uint8_t>                              m_heap_bytes;
	struct RefaultRange {
		uint64_t begin = 0;
		uint64_t end = 0;
		int64_t expires = 0;
	};
	mutable Common::AnnotatedMutex                    m_refault_mutex;
	std::array<RefaultRange, 32>                       m_stale_ring KYTY_GUARDED_BY(m_refault_mutex) {};
	std::array<RefaultRange, 256>                      m_refault_ring KYTY_GUARDED_BY(m_refault_mutex) {};
	uint64_t                                          m_stale_ring_next KYTY_GUARDED_BY(m_refault_mutex) = 0;
	uint64_t                                          m_refault_ring_next KYTY_GUARDED_BY(m_refault_mutex) = 0;
	bool                                              NoteRefaultedBlocks(uint64_t vaddr, uint64_t size);
	void                                              ForgetRefaultedBlocks(uint64_t vaddr, uint64_t size, bool age_eviction = false);
	[[nodiscard]] bool                                IsRefaultedBlock(uint64_t address, uint64_t size, int64_t now) const;
	void                                              KeepRefaultedBlocks(GuestMirror::Runs& victims) const;
	void                                              KeepRefaultedBlocks(GuestMirror::Runs& victims, int64_t now) const;
	MemoryTracker                                     m_memory_tracker;
	GpuWriteEpochTracker                              m_gpu_write_epochs {TRACKER_ADDRESS_SIZE / TRACKER_REGION_SIZE, TRACKER_REGION_SIZE};
	uint64_t                                          m_readback_count = 0;
	WriteTicks                                        m_write_ticks;
	// FB3C-P2: execution-proven write ticks (see LatestProvenGpuWriteTick).
	// Guarded by m_readback_state_mutex, exactly like m_write_ticks
	// (Assign under the lock in the three proven feed paths; Latest under
	// the lock in the query). Never fed by CommitWriteTicks/NoteGpuWrites.
	// FB3C-P7: GPU-only domain (feeds (a) bitmap-drain, (b) fence-proven
	// RegisterProvenGpuWrites, (c) NoteProvenWrite); uploads never Assign
	// here.
	WriteTicks                                        m_proven_write_ticks; // FB3C-P2; FB3C-P7 GPU domain
	// FB3C-P7: separate upload proven ticks (feed (d) NoteProvenUploads
	// only), read by LatestProvenGpuWriteTick over m_proven_upload_ranges
	// iff include_uploads. Same m_readback_state_mutex guarding; a
	// GPU-only query (include_uploads=false) never reads this member.
	WriteTicks                                        m_proven_upload_ticks; // FB3C-P7 upload domain
	std::vector<std::pair<uint64_t, uint64_t>>        m_pending_writes;
	struct InFlightReadback {
		uint64_t                    begin    = 0;
		uint64_t                    end      = 0;
		uint64_t                    tick     = 0;
		uint64_t                    batch_id = 0;
		ReadbackPublication::Ticket publication;
	};
	std::vector<InFlightReadback>                     m_inflight_readbacks;
	uint64_t                                          m_next_readback_batch    = 0;
	uint64_t                                          m_device_address_tick    = 0;
	std::atomic<uint64_t>                             m_device_address_epoch {0}; // PENDING-LOCK4
	bool                                              m_device_address_pending = false;
	struct ReadbackQueue {
		vk::CommandPool         pool    = nullptr;
		vk::CommandBuffer       command = nullptr;
		vk::Fence               fence   = nullptr;
		std::unique_ptr<Buffer> staging;
		uint32_t                completed = 0;
		void                    Finish(GraphicContext& graphics);
	};
	ReadbackQueue m_readback;
	struct ReadbackQueueSlot {
		ReadbackQueue     queue;
		ReadbackPublication publication;
		std::atomic<bool> busy {false};
	};
	std::array<ReadbackQueueSlot, 12> m_readback_slots;
	struct ReadbackQueueRead {
		ReadbackQueueSlot*                 slot = nullptr;
		std::vector<vk::BufferCopy>        copies;
		uint64_t                           total_size     = 0;
		uint64_t                           needed   = 0;
		uint64_t                           recorded = 0;
		uint64_t                           batch_id = 0;
		ReadbackPublication::Ticket        publication;
		struct Follower {
			uint64_t                    page = 0;
			std::vector<vk::BufferCopy> copies;
		};
		std::vector<Follower> followers;
	};
	void CompleteReadbackQueueRelease(uint64_t vaddr, uint64_t size, uint64_t pages_begin, uint64_t pages_end,
	                                  bool is_write, ReadbackQueueSlot* slot,
	                                  ReadbackPublication::Ticket publication, uint64_t recorded, uint64_t batch_id,
	                                  std::span<const ReadbackQueueRead::Follower> followers);
	void CompleteMainQueueRelease(uint64_t vaddr, uint64_t size, uint64_t pages_begin, uint64_t pages_end,
	                              uint64_t tick, bool is_write);
	void CompleteFollowerPages(std::span<const ReadbackQueueRead::Follower> followers);
	struct MirrorLine {
		uint32_t slot       = 0;
		uint64_t tick       = 0;
		uint64_t dirty_tick = 0;
		uint64_t last_use   = 0;
	};
	static constexpr uint64_t MirrorLineSize      = 64;
	static constexpr uint64_t MirrorMaxRead       = 256;
	static constexpr uint32_t MaxMirrorLines      = 8192;
	void                      SubmitGuestMirror(SubmitInfo& submit);
	void                      TickGuestMirror();
	std::unique_ptr<GuestMirror> m_guest_mirror;
	std::unique_ptr<GuestHostView> m_host_view;
	// One mirror-backed Buffer per segment. m_storage[0] is always present; in the default
	// single-segment configuration this is byte-for-byte the old one-buffer behaviour.
	std::vector<std::unique_ptr<Buffer>> m_storage;
	struct Promoted {
		uint64_t begin = 0;
		uint64_t end   = 0;
		uint64_t tick  = 0;
	};
	std::vector<Promoted>                             m_promoted;
	std::vector<vk::BufferCopy>                       m_ordered_staged;
	std::vector<std::pair<vk::Buffer, vk::BufferCopy>> m_ordered_direct;
	bool                                              m_guest_stores = false;
	std::array<uint64_t, 3>                           m_unimported_layout {UINT64_MAX, UINT64_MAX, UINT64_MAX};
	uint64_t                                          m_unimported_bytes = 0;
	std::unique_ptr<Buffer>                           m_host_access_download;
	uint64_t                                          m_host_accesses     = 0;
	uint32_t                                          m_host_access_seen  = 0;
	bool                                              m_host_access_read  = false;
	GuestMirror::Runs            m_fresh;
	GuestMirror::Runs            m_victims;
	MirrorEviction::Pacer        m_mirror_pacer;
	bool                         m_tracks_bda_uses    = false;
	uint64_t                     m_guest_mirror_line   = 0;
	uint64_t                     m_guest_mirror_frames = 0;
	uint64_t                     m_guest_mirror_evictions = 0;
	uint64_t                     m_mirror_given_back      = 0;
	uint64_t                     m_mirror_given_up        = 0;
	uint64_t                     m_admit_fresh_bytes      = 0;
	int64_t                      m_last_relief_ns         = 0;
	static constexpr int64_t     ReliefPeriodNs           = 5'000'000;
	void                      MarkMirrorLinesWritten(uint64_t vaddr, uint64_t size, uint64_t tick);
	void                      AddMirrorLine(uint64_t line);
	void                      RecordMirrorCopies(CommandBuffer& command);
	std::map<uint64_t, MirrorLine> m_mirror_lines;
	std::vector<uint64_t>          m_mirror_dirty;
	std::vector<uint32_t>          m_mirror_free_slots;
	std::unique_ptr<Buffer>        m_mirror;
	uint64_t                       m_mirror_uses      = 0;
	StreamBuffer                                      m_staging_buffer;
	struct UploadBatch;
	bool                                              m_upload_batching   = false;
	uint64_t                                          m_upload_batch_tick = 0;
	mutable std::mutex                                  m_watch_mutex;
	std::vector<std::pair<uint64_t, uint64_t>>        m_watch_ranges;
	std::atomic<bool>                                 m_has_buffer_watch {false};
	std::atomic<uint64_t>                             m_fault_drain_ring_next {0};
	std::vector<uint32_t>                             m_upload_batch_counts;
	std::vector<vk::BufferCopy>                       m_upload_batch_copies;
	vk::DescriptorSetLayout                           m_wait_set_layout = nullptr;
	vk::PipelineLayout                                m_wait_layout     = nullptr;
	vk::Pipeline                                      m_wait_pipeline   = nullptr;
	vk::PipelineLayout                                m_scatter_layout   = nullptr;
	vk::Pipeline                                      m_scatter_pipeline = nullptr;
	StreamBuffer                                      m_stream_buffer;
	StreamBuffer                                      m_download_buffer;
	// Buffers used when a non-waiting stream upload would wrap. They are kept for the
	// lifetime of the cache (bounded) because consumers can record their copy into a
	// command buffer in a later tick than the upload; a tick-deferred free is unsafe.
	std::vector<std::unique_ptr<Buffer>>              m_stream_upload_temps;
	uint64_t                                          m_stream_upload_temp_bytes = 0;
	StreamBuffer                                      m_device_buffer;
	TextureCache&                                     m_texture_cache;
	uint64_t                                          m_register_epoch     = 0;
	std::unique_ptr<StreamBuffer> m_table_upload;
	struct StreamMemo {
		uint64_t vaddr            = 0;
		uint64_t size             = 0;
		uint64_t window           = UINT64_MAX;
		uint64_t lap              = 0;
		uint64_t write_generation = 0;
		uint64_t offset           = 0;
	};
	static constexpr size_t                                  StreamMemoSlots = 1024;
	bool                                                     m_stream_in_place = false;
	std::unique_ptr<std::array<StreamMemo, StreamMemoSlots>> m_stream_memo =
	    std::make_unique<std::array<StreamMemo, StreamMemoSlots>>();
	struct WrittenMemo {
		uint64_t vaddr        = 0;
		uint64_t size         = 0;
		uint64_t cpu_epoch    = 0;
		uint64_t gpu_epoch    = 0;
		uint64_t region_epoch = 0;
		uint64_t registration = 0;
		[[nodiscard]] bool Covers(const WrittenMemo& now) const noexcept {
			return size != 0 && vaddr == now.vaddr && size == now.size && registration == now.registration &&
			       ((cpu_epoch == now.cpu_epoch && gpu_epoch == now.gpu_epoch) ||
			        (region_epoch != 0 && region_epoch == now.region_epoch));
		}
	};
	static constexpr size_t                                    WrittenMemoSlots = 1024;
	std::unique_ptr<std::array<WrittenMemo, WrittenMemoSlots>> m_written_memo =
	    std::make_unique<std::array<WrittenMemo, WrittenMemoSlots>>();
	static constexpr uint64_t StreamLeap = CACHING_PAGESIZE * 128;
	std::array<uint64_t, 16>  m_growth_ends {};
	uint32_t                  m_growth_next = 0;
	uint64_t m_gc_tick = 0;
	void                                       GrowRegionTables(uint64_t region);
	std::vector<uint32_t>                      m_region_buffer_count;
	std::vector<uint64_t>                      m_buffer_region_bits;
	std::vector<uint64_t>                      m_forced_region_bits;
	std::vector<uint64_t>                      m_region_forces;
	// Buffer watchpoints (KYTY_BUFFER_WATCH_SHADER, Class R F-experiment):
	// ranges registered at shader bind; upload/download/evict/forget
	// transitions intersecting them are logged with scheduler tick.
	void LogWatchTransition(const char* what, uint64_t address, uint64_t bytes);
	void NoteUpload(uint64_t address, uint64_t bytes) noexcept {
		if (m_has_buffer_watch.load(std::memory_order_relaxed)) {
			LogWatchTransition("upload", address, bytes);
		}
		if (m_copy_feedback_entries != 0) InvalidateCopyFeedback(address, bytes);
	}
	std::vector<uint64_t>                      m_synced_region_epochs;
	std::vector<std::pair<uint64_t, uint64_t>> m_sync_regions;
	void CollectSpanRanges(uint64_t span, uint64_t bytes, std::vector<std::pair<uint64_t, uint64_t>>& ranges);
	std::vector<std::pair<uint64_t, uint64_t>> m_span_ranges;
	std::vector<std::vector<vk::BufferCopy>>   m_span_copies;
	std::vector<uint64_t>                      m_span_sizes;
	std::vector<std::pair<uint64_t, uint64_t>> m_sync_spans;
	std::vector<std::pair<uint64_t, size_t>>                m_set_visits;
	std::vector<std::vector<std::pair<uint64_t, uint64_t>>> m_set_chunks;
	uint32_t m_device_syncs     = 0;
	uint32_t m_device_sync_pass = 0;
	uint32_t m_device_full_pass = 0;
	bool     m_kept_pages       = false;
	bool     m_windows_transient_uploads = false;
};

}

#endif
