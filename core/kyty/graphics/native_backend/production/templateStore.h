#pragma once

// Validated command-template persistence (Workstream ARCH, Task 4).
//
// Saves CommandTemplate recipes (TemplateKey + binding schema: every
// BindingRequirement field, including expected broker handles) to a single
// binary file, and loads them back only when every stamp still matches.
// A loaded template is a *recipe*, never a blindly replayed command buffer:
// the caller must still run ResourceBroker::ValidateTemplate against the
// live broker (handles/generations/owners are re-checked there; a template
// saved against generation 1 correctly fails validation after the backing
// resource was detached and re-attached at generation 2).
//
// File format (all integers little-endian, explicitly encoded):
//   header:  magic "KYTYTPL1" (8) | u32 format_version (=1)
//            u64 recompiler_stamp | u64 payload_checksum (FNV-1a-64 over
//            the payload) | u64 payload_size | u32 template_count
//   payload: per template: u64 template_version, TemplateKey fields
//            (u64 pass/pipeline/binding_schema, len-prefixed
//            descriptor_layout_tag, u64 barrier, u32 queue_family,
//            len-prefixed feature_set_tag, u64 feature_set_version,
//            len-prefixed device_tag, len-prefixed driver_tag), then
//            u32 binding_count and per binding: len-prefixed name,
//            u64 backing_id, u32 generation, u64 offset, len-prefixed
//            format_tag, u64 view_id, u32 access, u32 required_owner.
//
// Load validation, in order, each rejection carrying an exact reason plus
// expected/actual strings (TemplateStoreMismatch):
//   IoError (open/read failure) -> Truncated (short header/payload) ->
//   BadMagic -> UnsupportedFormatVersion -> ChecksumMismatch (any payload
//   byte tampered) -> Malformed (bad lengths/enums inside a checksummed
//   payload, duplicate TemplateKeys, or counts/sizes over the sanity caps:
//   64 MiB file, 4096 templates, 1024 bindings per template) -> stamp
//   mismatches: DeviceMismatch, DriverMismatch,
//   FeatureSetMismatch (tag and/or version), RecompilerMismatch (header
//   stamp vs expected). Stamp mismatches are collected per template (the
//   recompiler stamp once, globally) and reject the whole store: templates
//   are only meaningful for the device/driver/feature/recompiler that
//   produced them. On any failure the returned template list is empty --
//   stale templates are never handed back half-valid.
//
// Where the expected stamps come from (integrator, at load time):
//   device_tag/driver_tag/feature_set_* : the same strings the caller puts
//     in TemplateKey / pipeline descs (e.g. renderCompute's
//     "vendor:{:x} device:{:x}" / "vendor:{:x} driver:{:x}").
//   recompiler_stamp: ShaderStoreBuildStamp()
//     (graphics/host_gpu/renderer/pipeline/pipelineCache.h:1503) -- the
//     existing shader-store build stamp, which already mixes the build
//     stamp macro with the shader-translation options hash. It is passed
//     in explicitly so this GPU-free layer never includes the pipeline
//     cache; bump it (through the env override KYTY_SHADER_CACHE_STAMP or
//     a recompiler change) and every stored template is rejected here.
//
// Saves are atomic-ish: bytes go to "<path>.tmp" and are renamed over the
// destination, so a crash mid-save cannot leave a torn store that a later
// load might half-accept (the checksum would reject it anyway).

#include "graphics/native_backend/resourceBroker/commandTemplate.h"

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace Libs::Graphics::NativeBackend {

enum class TemplateStoreMismatchReason : uint8_t {
	None = 0,
	IoError,
	Truncated,
	BadMagic,
	UnsupportedFormatVersion,
	ChecksumMismatch,
	Malformed,
	DeviceMismatch,
	DriverMismatch,
	FeatureSetMismatch,
	RecompilerMismatch,
};
[[nodiscard]] inline const char* ToString(TemplateStoreMismatchReason reason) noexcept {
	switch (reason) {
		case TemplateStoreMismatchReason::None: return "None";
		case TemplateStoreMismatchReason::IoError: return "IoError";
		case TemplateStoreMismatchReason::Truncated: return "Truncated";
		case TemplateStoreMismatchReason::BadMagic: return "BadMagic";
		case TemplateStoreMismatchReason::UnsupportedFormatVersion: return "UnsupportedFormatVersion";
		case TemplateStoreMismatchReason::ChecksumMismatch: return "ChecksumMismatch";
		case TemplateStoreMismatchReason::Malformed: return "Malformed";
		case TemplateStoreMismatchReason::DeviceMismatch: return "DeviceMismatch";
		case TemplateStoreMismatchReason::DriverMismatch: return "DriverMismatch";
		case TemplateStoreMismatchReason::FeatureSetMismatch: return "FeatureSetMismatch";
		case TemplateStoreMismatchReason::RecompilerMismatch: return "RecompilerMismatch";
	}
	return "UnknownTemplateStoreMismatchReason";
}

struct TemplateStoreMismatch {
	TemplateStoreMismatchReason reason = TemplateStoreMismatchReason::None;
	size_t                      template_index = static_cast<size_t>(-1); // -1 for file-level problems
	std::string                 expected;
	std::string                 actual;
};

struct TemplateStoreResult {
	bool                                   ok = false;
	std::vector<CommandTemplate>           templates; // empty unless ok
	std::vector<TemplateStoreMismatch>     mismatches;
	[[nodiscard]] bool                     valid() const noexcept { return ok; }
	[[nodiscard]] bool has_reason(TemplateStoreMismatchReason reason) const noexcept {
		for (const TemplateStoreMismatch& m : mismatches) {
			if (m.reason == reason) return true;
		}
		return false;
	}
};

// One-line exact description, e.g.
// "template 0: DeviceMismatch expected='vendor:1002 device:73df' actual='vendor:10de device:2684'".
[[nodiscard]] std::string DescribeTemplateStoreMismatch(const TemplateStoreMismatch& mismatch);

// Current stamps a load must match. See header for where each comes from.
struct TemplateStoreExpectations {
	std::string device_tag;
	std::string driver_tag;
	std::string feature_set_tag;
	uint64_t    feature_set_version = 0;
	uint64_t    recompiler_stamp    = 0;
};

// Serializes `templates` under `recompiler_stamp` and writes them to `path`
// (via "<path>.tmp" + rename). Fails (ok==false, one IoError mismatch) on an
// empty path, an unwritable destination, or a string field that cannot be
// length-prefixed (Malformed). No exceptions escape (-fno-exceptions safe:
// all filesystem calls use error_code overloads).
[[nodiscard]] TemplateStoreResult SaveTemplateStore(const std::filesystem::path& path,
                                                    const std::vector<CommandTemplate>& templates,
                                                    uint64_t recompiler_stamp);

// Loads and fully validates the store at `path` against `expected`.
// See header for the exact rejection order/reasons. On success `templates`
// holds every stored template verbatim (handles/generations included --
// re-validate against the live broker before binding anything).
[[nodiscard]] TemplateStoreResult LoadTemplateStore(const std::filesystem::path& path,
                                                    const TemplateStoreExpectations& expected);

// In-memory holder behind the backend wiring (Workstream TPL): an ordered
// set of CommandTemplates keyed by TemplateKey. This is the object a
// VulkanBackend is pointed at via SetTemplateStore(); the free functions
// above remain the on-disk format. Upsert() replaces the template with an
// equal key (append/replace-by-key) or appends a new one, evicting the
// oldest entries beyond 4096 templates so growth stays bounded. Find() is
// const-only: its pointer is invalidated by the next Upsert() on any
// thread, so callers copy what they need. There is deliberately no mutable
// Find(): mutating a stored key/handles in place would bypass Upsert()'s
// invariants (the 4096 cap/eviction and the duplicate-key rejection on
// save/load). To change a template, copy it out, modify the copy, and
// Upsert() it back.
// LoadFromDisk() replaces the contents only on a fully successful load
// (stale stores are never handed back half-valid, matching LoadTemplateStore).
//
// Threading contract: every public method is safe to call concurrently from
// any threads (an internal mutex guards templates_; disk IO in
// SaveToDisk()/LoadFromDisk() runs outside it on a snapshot). Two escape
// hatches remain caller-disciplined: the pointer returned by Find() is
// valid only until the next Upsert()/LoadFromDisk() on any thread -- copy
// *the pointee* immediately, before any other thread can mutate the store
// (or use FindCopy(), which copies under the lock). templates() likewise
// returns a by-value snapshot taken under the lock, never a reference into
// the store. The store is a non-copyable identity object (it is meant to
// be borrowed by pointer, e.g. VulkanBackend::SetTemplateStore()); the
// mutex does not protect the backend's own template-store fields
// (template_store_/path/stamp/last save), which stay configure-before-use.
class TemplateStore {
public:
	TemplateStore() = default;
	TemplateStore(const TemplateStore&)            = delete;
	TemplateStore& operator=(const TemplateStore&) = delete;
	TemplateStore(TemplateStore&&)                 = delete;
	TemplateStore& operator=(TemplateStore&&)      = delete;

	void Upsert(CommandTemplate tmpl);
	// Pointer into templates_: valid only until the next Upsert()/
	// LoadFromDisk() on any thread. Copy the pointee immediately (see the
	// threading contract above); prefer FindCopy() across threads.
	[[nodiscard]] const CommandTemplate* Find(const TemplateKey& key) const noexcept;
	// Copy-out variant of Find(): the copy is made under the lock, so the
	// result is race-free against concurrent Upsert()/LoadFromDisk().
	[[nodiscard]] std::optional<CommandTemplate> FindCopy(const TemplateKey& key) const;
	[[nodiscard]] size_t size() const noexcept {
		const std::lock_guard lock(mutex_);
		return templates_.size();
	}
	[[nodiscard]] bool empty() const noexcept {
		const std::lock_guard lock(mutex_);
		return templates_.empty();
	}
	// By-value snapshot copied under the lock (never a reference into the
	// store, which a concurrent Upsert() could invalidate or mutate).
	[[nodiscard]] std::vector<CommandTemplate> templates() const {
		const std::lock_guard lock(mutex_);
		return templates_;
	}

	[[nodiscard]] TemplateStoreResult SaveToDisk(const std::filesystem::path& path,
	                                             uint64_t recompiler_stamp) const;
	[[nodiscard]] TemplateStoreResult LoadFromDisk(const std::filesystem::path& path,
	                                               const TemplateStoreExpectations& expected);

private:
	mutable std::mutex           mutex_;
	std::vector<CommandTemplate> templates_;
};

} // namespace Libs::Graphics::NativeBackend
