#pragma once

// §3.4 command-template key/validation data structures. A template is a
// validated recipe (key + binding requirements), never a blindly replayed
// recorded command buffer. Validation is exact: every key field and every
// dynamic binding is checked and each mismatch is reported with its reason.
// Handles inside requirements/bindings are broker ResourceHandles (backing
// identity + broker generation); ResourceBroker::ValidateTemplate resolves
// them against its facade overlay + live backing-store state, so a backing
// resource destroyed under the template surfaces as StaleGeneration, not as
// a silent stale bind. TemplateKey also carries the C4 stamp fields
// (device/driver/feature-set + version) whose change forces a rebuild.

#include "graphics/native_backend/resourceBroker/resourceTypes.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Libs::Graphics::NativeBackend {

struct TemplateKey {
	uint64_t pass_signature_hash = 0;   // native/AGC pass state hash
	uint64_t pipeline_state_hash = 0;   // pipeline state
	uint64_t binding_schema_hash = 0;   // descriptor layout + dynamic-binding schema
	std::string descriptor_layout_tag;  // human-readable layout identity
	uint64_t barrier_pattern_hash = 0;  // derived barrier set pattern
	uint32_t queue_family = 0;
	std::string feature_set_tag;        // device/driver feature set identity
	uint64_t feature_set_version = 0;   // bumps invalidate captured templates
	std::string device_tag;
	std::string driver_tag;
	bool operator==(const TemplateKey&) const = default;
};

struct BindingRequirement {
	std::string name; // matches DynamicBinding::name
	ResourceHandle expected_handle{};
	uint64_t offset = 0;
	std::string format_tag;
	uint64_t view_id = 0; // abstract view identity, 0 = no view
	AccessMode access = AccessMode::Read;
	// Unowned = any owner accepted. Otherwise the resource must currently be
	// held under this owner (the pass must have Acquire()d it first).
	BackendOwner required_owner = BackendOwner::Unowned;
};

struct DynamicBinding {
	std::string name;
	ResourceHandle handle{};
	uint64_t offset = 0;
	std::string format_tag;
	uint64_t view_id = 0;
	AccessMode access = AccessMode::Read;
};

struct CommandTemplate {
	TemplateKey key;
	uint64_t template_version = 0; // bumped when a template is rebuilt
	std::vector<BindingRequirement> bindings;
};

enum class MismatchReason : uint8_t {
	None = 0,
	// TemplateKey field mismatches (binding_index == kTemplateKeyMismatchIndex)
	PassSignatureMismatch,
	PipelineStateMismatch,
	BindingSchemaMismatch,
	DescriptorLayoutMismatch,
	BarrierPatternMismatch,
	QueueFamilyMismatch,
	FeatureSetMismatch,
	DeviceMismatch,
	DriverMismatch,
	// Binding-set mismatches
	BindingCountMismatch,
	MissingBinding,
	UnknownBinding,
	HandleMismatch,
	StaleGeneration,
	UnknownResource,
	OffsetMismatch,
	FormatMismatch,
	ViewMismatch,
	AccessMismatch,
	OwnerMismatch,
};
[[nodiscard]] inline const char* ToString(MismatchReason reason) noexcept {
	switch (reason) {
		case MismatchReason::None: return "None";
		case MismatchReason::PassSignatureMismatch: return "PassSignatureMismatch";
		case MismatchReason::PipelineStateMismatch: return "PipelineStateMismatch";
		case MismatchReason::BindingSchemaMismatch: return "BindingSchemaMismatch";
		case MismatchReason::DescriptorLayoutMismatch: return "DescriptorLayoutMismatch";
		case MismatchReason::BarrierPatternMismatch: return "BarrierPatternMismatch";
		case MismatchReason::QueueFamilyMismatch: return "QueueFamilyMismatch";
		case MismatchReason::FeatureSetMismatch: return "FeatureSetMismatch";
		case MismatchReason::DeviceMismatch: return "DeviceMismatch";
		case MismatchReason::DriverMismatch: return "DriverMismatch";
		case MismatchReason::BindingCountMismatch: return "BindingCountMismatch";
		case MismatchReason::MissingBinding: return "MissingBinding";
		case MismatchReason::UnknownBinding: return "UnknownBinding";
		case MismatchReason::HandleMismatch: return "HandleMismatch";
		case MismatchReason::StaleGeneration: return "StaleGeneration";
		case MismatchReason::UnknownResource: return "UnknownResource";
		case MismatchReason::OffsetMismatch: return "OffsetMismatch";
		case MismatchReason::FormatMismatch: return "FormatMismatch";
		case MismatchReason::ViewMismatch: return "ViewMismatch";
		case MismatchReason::AccessMismatch: return "AccessMismatch";
		case MismatchReason::OwnerMismatch: return "OwnerMismatch";
	}
	return "UnknownMismatchReason";
}

inline constexpr size_t kTemplateKeyMismatchIndex = static_cast<size_t>(-1);

struct BindingMismatch {
	size_t binding_index = kTemplateKeyMismatchIndex; // requirement index, or key sentinel
	std::string binding_name;
	MismatchReason reason = MismatchReason::None;
	std::string expected;
	std::string actual;
};

struct ValidationResult {
	std::vector<BindingMismatch> mismatches;
	[[nodiscard]] bool valid() const noexcept { return mismatches.empty(); }
	[[nodiscard]] bool requires_rebuild() const noexcept { return !valid(); }
	[[nodiscard]] bool has_reason(MismatchReason reason) const noexcept {
		for (const BindingMismatch& m : mismatches) {
			if (m.reason == reason) return true;
		}
		return false;
	}
	void add(BindingMismatch mismatch) { mismatches.push_back(std::move(mismatch)); }
};

// One-line, exact description: "binding 'tex' (index 1): FormatMismatch expected='R8_UNORM' actual='R32_UINT'".
[[nodiscard]] std::string DescribeMismatch(const BindingMismatch& mismatch);

} // namespace Libs::Graphics::NativeBackend
