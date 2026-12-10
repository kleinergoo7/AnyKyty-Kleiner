#include "graphics/native_backend/resourceBroker/resourceBroker.h"

#include <mutex>
#include <string>

namespace Libs::Graphics::NativeBackend {
namespace {

std::string AccessString(AccessMode access) {
	switch (access) {
		case AccessMode::None: return "None";
		case AccessMode::Read: return "Read";
		case AccessMode::Write: return "Write";
		case AccessMode::ReadWrite: return "ReadWrite";
	}
	return "UnknownAccess";
}

std::string HandleString(ResourceHandle handle) {
	return std::to_string(handle.backing_id) + ":" + std::to_string(handle.generation);
}

std::string FeatureString(const TemplateKey& key) {
	return key.feature_set_tag + "@" + std::to_string(key.feature_set_version);
}

} // namespace

std::string DescribeMismatch(const BindingMismatch& mismatch) {
	std::string out;
	if (mismatch.binding_index == kTemplateKeyMismatchIndex) {
		out = "template key: ";
	} else if (!mismatch.binding_name.empty()) {
		out = "binding '" + mismatch.binding_name + "' (index " + std::to_string(mismatch.binding_index) + "): ";
	} else {
		out = "binding (index " + std::to_string(mismatch.binding_index) + "): ";
	}
	out += ToString(mismatch.reason);
	out += " expected='" + mismatch.expected + "' actual='" + mismatch.actual + "'";
	return out;
}

ValidationResult ResourceBroker::ValidateTemplate(const CommandTemplate& tmpl, const TemplateKey& current_key,
                                                  std::span<const DynamicBinding> bindings) const {
	ValidationResult result;
	std::lock_guard lock(mutex_);
	const auto add_key = [&](MismatchReason reason, std::string expected, std::string actual) {
		result.add(BindingMismatch{kTemplateKeyMismatchIndex, "", reason, std::move(expected), std::move(actual)});
	};
	if (current_key.pass_signature_hash != tmpl.key.pass_signature_hash) {
		add_key(MismatchReason::PassSignatureMismatch, std::to_string(tmpl.key.pass_signature_hash),
		        std::to_string(current_key.pass_signature_hash));
	}
	if (current_key.pipeline_state_hash != tmpl.key.pipeline_state_hash) {
		add_key(MismatchReason::PipelineStateMismatch, std::to_string(tmpl.key.pipeline_state_hash),
		        std::to_string(current_key.pipeline_state_hash));
	}
	if (current_key.binding_schema_hash != tmpl.key.binding_schema_hash) {
		add_key(MismatchReason::BindingSchemaMismatch, std::to_string(tmpl.key.binding_schema_hash),
		        std::to_string(current_key.binding_schema_hash));
	}
	if (current_key.descriptor_layout_tag != tmpl.key.descriptor_layout_tag) {
		add_key(MismatchReason::DescriptorLayoutMismatch, tmpl.key.descriptor_layout_tag,
		        current_key.descriptor_layout_tag);
	}
	if (current_key.barrier_pattern_hash != tmpl.key.barrier_pattern_hash) {
		add_key(MismatchReason::BarrierPatternMismatch, std::to_string(tmpl.key.barrier_pattern_hash),
		        std::to_string(current_key.barrier_pattern_hash));
	}
	if (current_key.queue_family != tmpl.key.queue_family) {
		add_key(MismatchReason::QueueFamilyMismatch, std::to_string(tmpl.key.queue_family),
		        std::to_string(current_key.queue_family));
	}
	if (current_key.feature_set_tag != tmpl.key.feature_set_tag ||
	    current_key.feature_set_version != tmpl.key.feature_set_version) {
		add_key(MismatchReason::FeatureSetMismatch, FeatureString(tmpl.key), FeatureString(current_key));
	}
	if (current_key.device_tag != tmpl.key.device_tag) {
		add_key(MismatchReason::DeviceMismatch, tmpl.key.device_tag, current_key.device_tag);
	}
	if (current_key.driver_tag != tmpl.key.driver_tag) {
		add_key(MismatchReason::DriverMismatch, tmpl.key.driver_tag, current_key.driver_tag);
	}

	if (bindings.size() != tmpl.bindings.size()) {
		add_key(MismatchReason::BindingCountMismatch, std::to_string(tmpl.bindings.size()),
		        std::to_string(bindings.size()));
	}

	std::vector<bool> matched(bindings.size(), false);
	for (size_t i = 0; i < tmpl.bindings.size(); ++i) {
		const BindingRequirement& requirement = tmpl.bindings[i];
		const auto add = [&](MismatchReason reason, std::string expected, std::string actual) {
			result.add(BindingMismatch{i, requirement.name, reason, std::move(expected), std::move(actual)});
		};
		size_t found = bindings.size();
		for (size_t j = 0; j < bindings.size(); ++j) {
			if (!matched[j] && bindings[j].name == requirement.name) {
				found = j;
				break;
			}
		}
		if (found == bindings.size()) {
			add(MismatchReason::MissingBinding, HandleString(requirement.expected_handle), "<missing>");
			continue;
		}
		matched[found] = true;
		const DynamicBinding& dynamic = bindings[found];
		if (dynamic.handle.backing_id != requirement.expected_handle.backing_id) {
			add(MismatchReason::HandleMismatch, HandleString(requirement.expected_handle), HandleString(dynamic.handle));
		} else if (dynamic.handle.generation != requirement.expected_handle.generation) {
			add(MismatchReason::StaleGeneration, HandleString(requirement.expected_handle), HandleString(dynamic.handle));
		}
		// Registry truth: overlay generation + live backing existence/owner.
		const BrokerError classified = ClassifyHandleLocked(requirement.expected_handle);
		if (classified == BrokerError::InvalidHandle) {
			// Uninstantiated schema-only requirement (or a partially-zero
			// handle): fail closed as a handle mismatch, not a stale gen.
			add(MismatchReason::HandleMismatch, HandleString(requirement.expected_handle), "<invalid handle>");
		} else if (classified == BrokerError::UnknownResource) {
			add(MismatchReason::UnknownResource, HandleString(requirement.expected_handle), "<not attached>");
		} else if (classified != BrokerError::Ok) {
			add(MismatchReason::StaleGeneration, HandleString(requirement.expected_handle), "<stale>");
		} else if (!backing_.QueryResource(requirement.expected_handle.backing_id).has_value()) {
			add(MismatchReason::UnknownResource, HandleString(requirement.expected_handle), "<backing vanished>");
			// Lazily invalidate (generation bump) so a later re-registration of
			// this backing_id cannot resurrect the template's expected handle;
			// a second requirement on the same id then reports StaleGeneration.
			InvalidateOverlayLocked(requirement.expected_handle.backing_id);
		} else if (requirement.required_owner != BackendOwner::Unowned) {
			const Overlay* overlay = FindOverlayLocked(requirement.expected_handle.backing_id);
			if (overlay == nullptr || overlay->owner != requirement.required_owner || overlay->in_handoff) {
				std::string actual = overlay != nullptr ? ToString(overlay->owner) : "UnknownResource";
				if (overlay != nullptr && overlay->in_handoff) actual += " (in_handoff)";
				add(MismatchReason::OwnerMismatch, ToString(requirement.required_owner), actual);
			}
		}
		if (dynamic.offset != requirement.offset) {
			add(MismatchReason::OffsetMismatch, std::to_string(requirement.offset), std::to_string(dynamic.offset));
		}
		if (dynamic.format_tag != requirement.format_tag) {
			add(MismatchReason::FormatMismatch, requirement.format_tag, dynamic.format_tag);
		}
		if (dynamic.view_id != requirement.view_id) {
			add(MismatchReason::ViewMismatch, std::to_string(requirement.view_id), std::to_string(dynamic.view_id));
		}
		if ((static_cast<uint32_t>(requirement.access) & ~0x3u) != 0 ||
		    (static_cast<uint32_t>(dynamic.access) & ~0x3u) != 0) {
			// Equal-but-invalid access values must not pass the equality
			// check below; reject out-of-range enums on either side.
			add(MismatchReason::AccessMismatch, "<valid AccessMode>",
			    AccessString(requirement.access) + "/" + AccessString(dynamic.access));
		} else if (dynamic.access != requirement.access) {
			add(MismatchReason::AccessMismatch, AccessString(requirement.access), AccessString(dynamic.access));
		}
	}
	for (size_t j = 0; j < bindings.size(); ++j) {
		if (!matched[j]) {
			result.add(BindingMismatch{j, bindings[j].name, MismatchReason::UnknownBinding, "<none>",
			                           HandleString(bindings[j].handle)});
		}
	}
	return result;
}

} // namespace Libs::Graphics::NativeBackend
