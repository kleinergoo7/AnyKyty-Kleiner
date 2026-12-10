#include "graphics/native_backend/backend/compositeShaders.h"
#include "graphics/native_backend/backend/computeShaders.h"
#include "graphics/native_backend/backend/nativeBackend.h"

#include <cstdlib>
#include <string>

namespace Libs::Graphics::NativeBackend {
namespace {

constexpr uint64_t kFnvOffset = 1469598103934665603ull;
constexpr uint64_t kFnvPrime  = 1099511628211ull;
constexpr uint32_t kSpirVMagic = 0x07230203u;

uint64_t Mix(uint64_t hash, uint64_t value) noexcept {
	hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
	return hash;
}

uint64_t HashText(uint64_t hash, const char* text) noexcept {
	if (text == nullptr) return Mix(hash, 0);
	uint64_t out = hash;
	for (const char* p = text; *p != '\0'; ++p) {
		out ^= static_cast<uint8_t>(*p);
		out *= kFnvPrime;
	}
	return out;
}

} // namespace

uint64_t HashWords(std::span<const uint32_t> words) noexcept {
	uint64_t hash = kFnvOffset;
	for (const uint32_t w : words) {
		hash ^= w;
		hash *= kFnvPrime;
	}
	return Mix(hash, words.size());
}

bool SpirVWordsValid(std::span<const uint32_t> words) noexcept {
	return words.size() >= 5 && words[0] == kSpirVMagic;
}

TemplateKey MakeCompositeTemplateKey(const CompositePipelineDesc& desc) {
	TemplateKey key;
	key.pass_signature_hash   = HashText(kFnvOffset, "native_backend/composite/v1");
	const std::span<const uint32_t> vertex_spirv =
	    desc.vertex_spirv.empty() ? std::span<const uint32_t>(kCompositeVertexSpirV, kCompositeVertexSpirVCount)
	                              : desc.vertex_spirv;
	const std::span<const uint32_t> fragment_spirv =
	    desc.fragment_spirv.empty() ? std::span<const uint32_t>(kCompositeFragmentSpirV, kCompositeFragmentSpirVCount)
	                                : desc.fragment_spirv;
	key.pipeline_state_hash   = Mix(HashWords(vertex_spirv), HashWords(fragment_spirv));
	key.pipeline_state_hash   = Mix(key.pipeline_state_hash,
	                                static_cast<uint64_t>(desc.color_format) * 1315423911ull);
	key.pipeline_state_hash   = HashText(key.pipeline_state_hash, desc.vertex_entry);
	key.pipeline_state_hash   = HashText(key.pipeline_state_hash, desc.fragment_entry);
	key.binding_schema_hash   = HashText(kFnvOffset, "composite:set0/binding0:combined_image_sampler:fragment");
	key.descriptor_layout_tag = "native_composite_v1/set0-binding0-sampled";
	key.barrier_pattern_hash  = HashText(kFnvOffset, "composite:undefined->color_attachment,draw3,color_attachment->after");
	key.queue_family          = desc.queue_family;
	key.feature_set_tag       = desc.feature_set_tag;
	key.feature_set_version   = desc.feature_set_version;
	key.device_tag            = desc.device_tag;
	key.driver_tag            = desc.driver_tag;
	return key;
}

bool CompositeEnvValueEnabled(const char* value) noexcept {
	if (value == nullptr || value[0] == '\0') return false;
	return !(value[0] == '0' && value[1] == '\0');
}

bool DrawEnabledFromEnv() noexcept {
	return CompositeEnvValueEnabled(std::getenv("KYTY_NATIVE_BACKEND_DRAW")) ||
	       CompositeEnvValueEnabled(std::getenv("KYTY_RAGE_NATIVE_DRAW"));
}

bool CompositeEnabledFromEnv() noexcept {
	// Legacy alias retained for existing harnesses/scripts.
	return CompositeEnvValueEnabled(std::getenv("KYTY_NATIVE_BACKEND_COMPOSITE")) ||
	       CompositeEnvValueEnabled(std::getenv("KYTY_RAGE_NATIVE_COMPOSITE"));
}

TemplateKey MakeComputeTemplateKey(const ComputePipelineDesc& desc) {
	TemplateKey key;
	key.pass_signature_hash   = HashText(kFnvOffset, "native_backend/compute/v1");
	const std::span<const uint32_t> spirv =
	    desc.spirv.empty() ? std::span<const uint32_t>(kComputeFillSpirV, kComputeFillSpirVCount) : desc.spirv;
	key.pipeline_state_hash   = HashWords(spirv);
	key.pipeline_state_hash   = HashText(key.pipeline_state_hash, desc.entry);
	// Binding schema already hashed here; the push-constant schema is
	// included explicitly (fixed descriptor text plus the desc's
	// stage/offset/size mixed in numerically) so any push-schema change
	// changes binding_schema_hash and forces a layout rebuild.
	key.binding_schema_hash = HashText(kFnvOffset, "compute:set0/binding0:storage_buffer:compute;push:compute:0:8");
	key.binding_schema_hash = Mix(key.binding_schema_hash, static_cast<uint64_t>(desc.push_constant_stage));
	key.binding_schema_hash = Mix(key.binding_schema_hash, static_cast<uint64_t>(desc.push_constant_offset));
	key.binding_schema_hash =
	    Mix(key.binding_schema_hash, static_cast<uint64_t>(desc.push_constant_size) * 1315423911ull);
	key.descriptor_layout_tag = "native_compute_v1/set0-binding0-storage-buffer+push8";
	key.barrier_pattern_hash  = HashText(kFnvOffset, "compute:dispatch(compute_shader)");
	key.queue_family          = desc.queue_family;
	key.feature_set_tag       = desc.feature_set_tag;
	key.feature_set_version   = desc.feature_set_version;
	key.device_tag            = desc.device_tag;
	key.driver_tag            = desc.driver_tag;
	return key;
}

bool ComputeEnvValueEnabled(const char* value) noexcept { return CompositeEnvValueEnabled(value); }

bool ComputeEnabledFromEnv() noexcept {
	return ComputeEnvValueEnabled(std::getenv("KYTY_NATIVE_BACKEND_COMPUTE")) ||
	       ComputeEnvValueEnabled(std::getenv("KYTY_RAGE_NATIVE_COMPUTE"));
}

TemplateKey MakeGraphicsTemplateKey(const GraphicsPipelineDesc& desc) {
	TemplateKey key;
	// Caller-supplied pass signature wins; zero resolves to the fixed
	// adopted-graphics stamp so identical descs hash identically.
	key.pass_signature_hash =
	    desc.pass_signature_hash != 0 ? desc.pass_signature_hash
	                                  : HashText(kFnvOffset, "native_backend/graphics-adopted/v1");
	key.pipeline_state_hash   = desc.pipeline_state_hash;
	key.binding_schema_hash   = desc.binding_schema_hash;
	key.descriptor_layout_tag = desc.descriptor_layout_tag;
	key.barrier_pattern_hash  = desc.barrier_pattern_hash;
	key.queue_family          = desc.queue_family;
	key.feature_set_tag       = desc.feature_set_tag;
	key.feature_set_version   = desc.feature_set_version;
	key.device_tag            = desc.device_tag;
	key.driver_tag            = desc.driver_tag;
	return key;
}

BindingRequirement MakeCompositeBindingRequirement(const CompositePipelineDesc& desc,
                                                   ResourceHandle expected_handle) noexcept {
	(void)desc; // color format is the render target, not the sampled source
	BindingRequirement requirement;
	requirement.name            = kCompositeBindingName;
	requirement.expected_handle = expected_handle;
	requirement.offset          = 0;
	requirement.format_tag      = "combined_image_sampler";
	requirement.view_id         = 0;
	requirement.access          = AccessMode::Read;
	requirement.required_owner  = BackendOwner::SharedRead;
	return requirement;
}

BindingRequirement MakeComputeBindingRequirement(const ComputePipelineDesc& desc,
                                                 ResourceHandle expected_handle) noexcept {
	(void)desc; // push-constant schema is hashed into the key, not the binding
	BindingRequirement requirement;
	requirement.name            = kComputeBindingName;
	requirement.expected_handle = expected_handle;
	requirement.offset          = 0;
	requirement.format_tag      = "storage_buffer";
	requirement.view_id         = 0;
	requirement.access          = AccessMode::ReadWrite;
	requirement.required_owner  = BackendOwner::Native;
	return requirement;
}

CommandTemplate MakeCompositeCommandTemplate(const CompositePipelineDesc& desc, ResourceHandle expected_handle) {
	CommandTemplate tmpl;
	tmpl.key              = MakeCompositeTemplateKey(desc);
	tmpl.template_version = 1;
	tmpl.bindings.push_back(MakeCompositeBindingRequirement(desc, expected_handle));
	return tmpl;
}

CommandTemplate MakeComputeCommandTemplate(const ComputePipelineDesc& desc, ResourceHandle expected_handle) {
	CommandTemplate tmpl;
	tmpl.key              = MakeComputeTemplateKey(desc);
	tmpl.template_version = 1;
	tmpl.bindings.push_back(MakeComputeBindingRequirement(desc, expected_handle));
	return tmpl;
}

} // namespace Libs::Graphics::NativeBackend
