#pragma once

// Phase 0.5 (NATIVE_BACKEND_BACKEND_PLAN §3.3-3.4): shared types for the
// ResourceBroker, under upstream conflict C1 resolution
// (docs/dev/experimental/UPSTREAM_SYNTHESIS.md §5): the broker is a FACADE
// over the existing MemoryTracker / guestMirror / VMA infrastructure, NOT a
// second parallel resource registry. Resource lifetime, dirty bits, page
// residency and VMA allocation stay single-owned by the existing tracker,
// mirror and caches (see resourceBroker.h for the backing-store contract).
// This header only adds the broker's own overlay vocabulary: generations,
// ownership tokens, per-pass usage and handoff sync points.
//
// Dependency-light: stdlib only, no Vulkan types, no exceptions/RTTI
// assumptions (the kyty_gpu glob compiles this tree with -fno-exceptions
// -fno-rtti). Abstract stage/access enums are mapped to real Vulkan
// stages/masks by the backend at pass-submission time.

#include <cstdint>
#include <optional>
#include <variant> // std::monostate (StatusResult payload)
#include <string>
#include <utility>
#include <vector>

namespace Libs::Graphics::NativeBackend {

// Broker handle wrapping a backing-store resource identity. `backing_id` is
// opaque to the broker: the adapter over the existing caches/tracker assigns
// it (e.g. a stable index into the owning cache). `generation` is the
// broker-added incarnation counter for that backing_id; it is bumped when
// the backing resource is detached/invalidated, so stale handles for a
// reused backing_id never compare equal to the live one.
struct ResourceHandle {
	uint64_t backing_id = 0;
	uint32_t generation = 0;

	[[nodiscard]] bool valid() const noexcept { return backing_id != 0 && generation != 0; }
	bool operator==(const ResourceHandle&) const = default;
};
inline constexpr ResourceHandle kInvalidResourceHandle{};

enum class BackendOwner : uint8_t {
	Unowned = 0, // no active ownership token
	Native,      // native-backend backend (exclusive)
	Fallback,    // frozen original renderer (exclusive)
	SharedRead,  // any number of concurrent readers, never writers
};
[[nodiscard]] inline const char* ToString(BackendOwner owner) noexcept {
	switch (owner) {
		case BackendOwner::Unowned: return "Unowned";
		case BackendOwner::Native: return "Native";
		case BackendOwner::Fallback: return "Fallback";
		case BackendOwner::SharedRead: return "SharedRead";
	}
	return "UnknownOwner";
}

enum class ResourceKind : uint8_t { Unknown = 0, Buffer, Image, Sampler };

enum class ResidencyTier : uint8_t {
	DeviceLocal = 0,
	HostSpill,
	GuestMirror, // guest-visible/fallback memory (§3.3: 40 GiB mirror stays)
};

// Descriptor DTO returned BY the backing store (queried live, never stored
// long-term by the broker). A real adapter fills this from the owning
// cache/tracker entry: kind/size/format from the cache entry, residency
// from GuestMirror membership or VMA primary-vs-spill allocator choice.
struct BackingResourceInfo {
	uint64_t backing_id = 0;
	std::string name;
	ResourceKind kind = ResourceKind::Unknown;
	ResidencyTier residency = ResidencyTier::DeviceLocal;
	uint64_t size_bytes = 0;
	// Abstract format tag (e.g. "R8_UNORM", "R32_UINT"), never a Vulkan enum,
	// so template validation stays testable without a GPU.
	std::string format_tag;
	// Guest range this resource is tracked/mirrored under, 0 if none. When
	// nonzero, the backing store's dirty queries (MemoryTracker in the real
	// adapter) describe CPU/GPU modification state for this range.
	uint64_t guest_vaddr = 0;
	uint64_t guest_size = 0;
};

// The seam between the broker facade and existing infrastructure. The real
// adapter (integrator follow-up, deliberately not in this Phase-0.5 core so
// it stays testable without a GPU) implements this over:
//   * descriptor/residency/existence: the renderer buffer/image caches and
//     GraphicContext's VMA primary/spill allocators + GuestMirror;
//   * guest dirty state: MemoryTracker::IsRegionCpuModified /
//     IsRegionGpuModified (range-based, PageManager/RegionManager backed);
//   * change notification: the cache/tracker destroy path calls
//     ResourceBroker::InvalidateBackingResource() before freeing.
// Implementations must be const-queryable and must return nullopt for
// backing_ids that no longer exist.
struct IResourceBackingStore {
	virtual ~IResourceBackingStore() = default;
	[[nodiscard]] virtual std::optional<BackingResourceInfo> QueryResource(uint64_t backing_id) const = 0;
	// Adapters over MemoryTracker override these with
	// IsRegionCpuModified/IsRegionGpuModified. Default false is only correct
	// for backing resources that carry no guest range.
	[[nodiscard]] virtual bool IsGuestRangeCpuModified(uint64_t /*vaddr*/, uint64_t /*size*/) const { return false; }
	[[nodiscard]] virtual bool IsGuestRangeGpuModified(uint64_t /*vaddr*/, uint64_t /*size*/) const { return false; }
};

enum class AccessMode : uint32_t { None = 0, Read = 1, Write = 2, ReadWrite = Read | Write };
[[nodiscard]] inline constexpr bool HasRead(AccessMode a) noexcept {
	return (static_cast<uint32_t>(a) & static_cast<uint32_t>(AccessMode::Read)) != 0;
}
[[nodiscard]] inline constexpr bool HasWrite(AccessMode a) noexcept {
	return (static_cast<uint32_t>(a) & static_cast<uint32_t>(AccessMode::Write)) != 0;
}
[[nodiscard]] inline constexpr AccessMode MergeAccess(AccessMode a, AccessMode b) noexcept {
	return static_cast<AccessMode>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

enum class PipelineStageAbstract : uint8_t {
	TopOfPipe = 0,
	Transfer,
	VertexShader,
	FragmentShader,
	ComputeShader,
	ColorAttachmentOutput,
	DepthStencilAttachment,
	Host,
	BottomOfPipe,
};

struct PassId {
	uint64_t value = 0;
	[[nodiscard]] bool valid() const noexcept { return value != 0; }
	bool operator==(const PassId&) const = default;
};

// One declared use of a resource in one pass. Barriers are derived from these
// declarations (§3.3), never guessed at submission time.
struct UsageDeclaration {
	ResourceHandle handle{};
	AccessMode access = AccessMode::None;
	PipelineStageAbstract stage = PipelineStageAbstract::TopOfPipe;
};

struct BarrierRequirement {
	ResourceHandle handle{};
	AccessMode access = AccessMode::None;
	PipelineStageAbstract stage = PipelineStageAbstract::TopOfPipe;
};

// Abstract timeline sync point. broker_id rejects points minted by another
// broker; timeline_value is this broker's monotonic abstract clock. A later
// phase maps SignalTimeline()/this point onto a VkTimelineSemaphore signal
// at submission time -- this component never submits anything itself.
struct SyncPoint {
	uint64_t broker_id = 0;
	uint64_t timeline_value = 0;
	[[nodiscard]] bool valid() const noexcept { return broker_id != 0 && timeline_value != 0; }
	bool operator==(const SyncPoint&) const = default;
};

struct OwnershipToken {
	ResourceHandle handle{};
	BackendOwner owner = BackendOwner::Unowned;
	uint64_t token_id = 0;
	uint64_t generation = 0; // handle.generation at issue time
	uint64_t issued_timeline = 0;
	[[nodiscard]] bool valid() const noexcept { return token_id != 0 && handle.valid(); }
};

// Recorded, explicit ownership transfer at a pass/queue boundary (§3.2-3.3).
// Created by Handoff() (old token consumed), completed exactly once by
// AcceptHandoff() presenting the same SyncPoint, or undone by CancelHandoff().
struct HandoffToken {
	ResourceHandle handle{};
	BackendOwner from_owner = BackendOwner::Unowned;
	BackendOwner to_owner = BackendOwner::Unowned;
	uint64_t handoff_id = 0;
	uint64_t generation = 0;
	SyncPoint sync_point{};
	[[nodiscard]] bool valid() const noexcept {
		return handoff_id != 0 && handle.valid() && sync_point.valid();
	}
	bool operator==(const HandoffToken&) const = default;
};

enum class BrokerError : uint8_t {
	Ok = 0,
	InvalidHandle,
	InvalidArgument,
	UnknownResource,
	StaleGeneration,
	AlreadyAttached,
	DoubleOwnership,
	InvalidUsage,
	NoUsageDeclared,
	TokenNotActive,
	WrongOwner,
	InvalidOwnerTransition,
	SyncPointRequired,
	SyncPointForeign,
	SyncPointStale,
	SyncPointMismatch,
	ResourceInHandoff,
	HandoffNotPending,
	HandoffStale,
	StillReferenced,
};
[[nodiscard]] inline const char* ToString(BrokerError error) noexcept {
	switch (error) {
		case BrokerError::Ok: return "Ok";
		case BrokerError::InvalidHandle: return "InvalidHandle";
		case BrokerError::InvalidArgument: return "InvalidArgument";
		case BrokerError::UnknownResource: return "UnknownResource";
		case BrokerError::StaleGeneration: return "StaleGeneration";
		case BrokerError::AlreadyAttached: return "AlreadyAttached";
		case BrokerError::DoubleOwnership: return "DoubleOwnership";
		case BrokerError::InvalidUsage: return "InvalidUsage";
		case BrokerError::NoUsageDeclared: return "NoUsageDeclared";
		case BrokerError::TokenNotActive: return "TokenNotActive";
		case BrokerError::WrongOwner: return "WrongOwner";
		case BrokerError::InvalidOwnerTransition: return "InvalidOwnerTransition";
		case BrokerError::SyncPointRequired: return "SyncPointRequired";
		case BrokerError::SyncPointForeign: return "SyncPointForeign";
		case BrokerError::SyncPointStale: return "SyncPointStale";
		case BrokerError::SyncPointMismatch: return "SyncPointMismatch";
		case BrokerError::ResourceInHandoff: return "ResourceInHandoff";
		case BrokerError::HandoffNotPending: return "HandoffNotPending";
		case BrokerError::HandoffStale: return "HandoffStale";
		case BrokerError::StillReferenced: return "StillReferenced";
	}
	return "UnknownBrokerError";
}

template <typename T>
struct BrokerResult {
	bool ok = false;
	T value{};
	BrokerError error = BrokerError::Ok;
	std::string message;

	[[nodiscard]] explicit operator bool() const noexcept { return ok; }
	[[nodiscard]] static BrokerResult Success(T result = T{}) {
		return BrokerResult{true, std::move(result), BrokerError::Ok, {}};
	}
	[[nodiscard]] static BrokerResult Failure(BrokerError err, std::string msg) {
		return BrokerResult{false, T{}, err, std::move(msg)};
	}
};

using StatusResult = BrokerResult<std::monostate>;

// Snapshot merging broker overlay state (owner/refcount) with live backing
// state (desc/residency/dirty flags) queried at call time. Returned by value.
struct ResourceInfo {
	ResourceHandle handle{};
	BackingResourceInfo backing;
	BackendOwner owner = BackendOwner::Unowned;
	uint32_t ref_count = 0; // active ownership tokens (0/1 exclusive, N shared)
	bool in_handoff = false;
	bool cpu_modified = false; // backing dirty query, guest ranges only
	bool gpu_modified = false;
};

} // namespace Libs::Graphics::NativeBackend
