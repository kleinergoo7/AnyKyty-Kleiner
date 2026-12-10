#include "graphics/native_backend/production/templateStore.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <utility>

namespace Libs::Graphics::NativeBackend {
namespace {

constexpr std::array<char, 8> kMagic {'K', 'Y', 'T', 'Y', 'T', 'P', 'L', '1'};
constexpr uint32_t            kFormatVersion = 1;
constexpr uint32_t            kMaxStringBytes = 1u << 20; // sanity cap for corrupt lengths
constexpr size_t              kHeaderSize     = 8 + 4 + 8 + 8 + 8 + 4;

using Bytes = std::vector<uint8_t>;

// FNV-1a 64: deterministic, dependency-free tamper evidence for the payload.
// (Integrity, not security: a deliberate re-save recomputes it trivially.)
uint64_t PayloadChecksum(const uint8_t* data, size_t size) noexcept {
	uint64_t hash = 14695981039346656037ull;
	for (size_t i = 0; i < size; ++i) {
		hash ^= data[i];
		hash *= 1099511628211ull;
	}
	return hash;
}

void AppendU32(Bytes& out, uint32_t value) {
	for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<uint8_t>((value >> shift) & 0xffu));
}
void AppendU64(Bytes& out, uint64_t value) {
	for (int shift = 0; shift < 64; shift += 8) out.push_back(static_cast<uint8_t>((value >> shift) & 0xffu));
}
bool AppendString(Bytes& out, const std::string& text) {
	if (text.size() > kMaxStringBytes) return false;
	AppendU32(out, static_cast<uint32_t>(text.size()));
	out.insert(out.end(), text.begin(), text.end());
	return true;
}

struct Reader {
	const uint8_t* data = nullptr;
	size_t         size = 0;
	size_t         pos  = 0;

	[[nodiscard]] size_t Remaining() const noexcept { return size - pos; }

	bool ReadU32(uint32_t& value) noexcept {
		if (Remaining() < 4) return false;
		value = 0;
		for (int shift = 0; shift < 32; shift += 8) value |= static_cast<uint32_t>(data[pos++]) << shift;
		return true;
	}
	bool ReadU64(uint64_t& value) noexcept {
		if (Remaining() < 8) return false;
		value = 0;
		for (int shift = 0; shift < 64; shift += 8) value |= static_cast<uint64_t>(data[pos++]) << shift;
		return true;
	}
	bool ReadString(std::string& text) {
		uint32_t length = 0;
		if (!ReadU32(length) || length > kMaxStringBytes || Remaining() < length) return false;
		text.assign(reinterpret_cast<const char*>(data + pos), length);
		pos += length;
		return true;
	}
};

TemplateStoreMismatch FileMismatch(TemplateStoreMismatchReason reason, std::string expected, std::string actual) {
	return TemplateStoreMismatch{reason, static_cast<size_t>(-1), std::move(expected), std::move(actual)};
}

TemplateStoreResult Failure(TemplateStoreMismatch mismatch) {
	TemplateStoreResult result;
	result.ok = false;
	result.mismatches.push_back(std::move(mismatch));
	return result;
}

bool SerializePayload(const std::vector<CommandTemplate>& templates, Bytes& payload) {
	if (templates.size() > std::numeric_limits<uint32_t>::max()) return false;
	for (const CommandTemplate& tmpl : templates) {
		AppendU64(payload, tmpl.template_version);
		const TemplateKey& key = tmpl.key;
		AppendU64(payload, key.pass_signature_hash);
		AppendU64(payload, key.pipeline_state_hash);
		AppendU64(payload, key.binding_schema_hash);
		if (!AppendString(payload, key.descriptor_layout_tag)) return false;
		AppendU64(payload, key.barrier_pattern_hash);
		AppendU32(payload, key.queue_family);
		if (!AppendString(payload, key.feature_set_tag)) return false;
		AppendU64(payload, key.feature_set_version);
		if (!AppendString(payload, key.device_tag)) return false;
		if (!AppendString(payload, key.driver_tag)) return false;
		if (tmpl.bindings.size() > std::numeric_limits<uint32_t>::max()) return false;
		AppendU32(payload, static_cast<uint32_t>(tmpl.bindings.size()));
		for (const BindingRequirement& binding : tmpl.bindings) {
			if (!AppendString(payload, binding.name)) return false;
			AppendU64(payload, binding.expected_handle.backing_id);
			AppendU32(payload, binding.expected_handle.generation);
			AppendU64(payload, binding.offset);
			if (!AppendString(payload, binding.format_tag)) return false;
			AppendU64(payload, binding.view_id);
			AppendU32(payload, static_cast<uint32_t>(binding.access));
			AppendU32(payload, static_cast<uint32_t>(binding.required_owner));
		}
	}
	return true;
}

bool DeserializePayload(Reader& reader, uint32_t template_count, std::vector<CommandTemplate>& templates) {
	templates.clear();
	for (uint32_t t = 0; t < template_count; ++t) {
		CommandTemplate tmpl;
		uint32_t        access_bits = 0;
		uint32_t        owner_bits  = 0;
		if (!reader.ReadU64(tmpl.template_version) || !reader.ReadU64(tmpl.key.pass_signature_hash) ||
		    !reader.ReadU64(tmpl.key.pipeline_state_hash) || !reader.ReadU64(tmpl.key.binding_schema_hash) ||
		    !reader.ReadString(tmpl.key.descriptor_layout_tag) || !reader.ReadU64(tmpl.key.barrier_pattern_hash) ||
		    !reader.ReadU32(tmpl.key.queue_family) || !reader.ReadString(tmpl.key.feature_set_tag) ||
		    !reader.ReadU64(tmpl.key.feature_set_version) || !reader.ReadString(tmpl.key.device_tag) ||
		    !reader.ReadString(tmpl.key.driver_tag)) {
			return false;
		}
		uint32_t binding_count = 0;
		if (!reader.ReadU32(binding_count)) return false;
		for (uint32_t b = 0; b < binding_count; ++b) {
			BindingRequirement binding;
			if (!reader.ReadString(binding.name) || !reader.ReadU64(binding.expected_handle.backing_id) ||
			    !reader.ReadU32(binding.expected_handle.generation) || !reader.ReadU64(binding.offset) ||
			    !reader.ReadString(binding.format_tag) || !reader.ReadU64(binding.view_id) ||
			    !reader.ReadU32(access_bits) || !reader.ReadU32(owner_bits)) {
				return false;
			}
			// Reject enum values this build cannot represent instead of
			// silently truncating them into a different access/owner.
			if ((access_bits & ~0x3u) != 0 || owner_bits > static_cast<uint32_t>(BackendOwner::SharedRead)) {
				return false;
			}
			binding.access          = static_cast<AccessMode>(access_bits);
			binding.required_owner  = static_cast<BackendOwner>(owner_bits);
			tmpl.bindings.push_back(std::move(binding));
		}
		templates.push_back(std::move(tmpl));
	}
	return reader.Remaining() == 0;
}

std::string FeatureString(const std::string& tag, uint64_t version) {
	return tag + "@" + std::to_string(version);
}

} // namespace

std::string DescribeTemplateStoreMismatch(const TemplateStoreMismatch& mismatch) {
	std::string out;
	if (mismatch.template_index == static_cast<size_t>(-1)) {
		out = "template store: ";
	} else {
		out = "template " + std::to_string(mismatch.template_index) + ": ";
	}
	out += ToString(mismatch.reason);
	out += " expected='" + mismatch.expected + "' actual='" + mismatch.actual + "'";
	return out;
}

TemplateStoreResult SaveTemplateStore(const std::filesystem::path& path,
                                      const std::vector<CommandTemplate>& templates, uint64_t recompiler_stamp) {
	if (path.empty()) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, "<path>", "<empty>"));
	}
	Bytes payload;
	if (!SerializePayload(templates, payload)) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::Malformed, "serializable templates",
		                            std::to_string(templates.size()) + " templates"));
	}
	Bytes header;
	header.insert(header.end(), kMagic.begin(), kMagic.end());
	AppendU32(header, kFormatVersion);
	AppendU64(header, recompiler_stamp);
	AppendU64(header, PayloadChecksum(payload.data(), payload.size()));
	AppendU64(header, static_cast<uint64_t>(payload.size()));
	AppendU32(header, static_cast<uint32_t>(templates.size()));

	std::filesystem::path tmp_path = path;
	tmp_path += ".tmp";
	{
		std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
		if (!out) {
			return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), "<open failed>"));
		}
		out.write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(header.size()));
		out.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
		out.flush();
		if (!out) {
			std::error_code ignored;
			std::filesystem::remove(tmp_path, ignored);
			return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), "<write failed>"));
		}
	}
	std::error_code ec;
	std::filesystem::rename(tmp_path, path, ec);
	if (ec) {
		std::error_code ignored;
		std::filesystem::remove(tmp_path, ignored);
		return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), ec.message()));
	}
	TemplateStoreResult result;
	result.ok = true;
	return result;
}

TemplateStoreResult LoadTemplateStore(const std::filesystem::path& path,
                                      const TemplateStoreExpectations& expected) {
	std::ifstream in(path, std::ios::binary | std::ios::ate);
	if (!in) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), "<open failed>"));
	}
	const std::streamoff file_size = in.tellg();
	if (file_size < 0) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), "<seek failed>"));
	}
	if (static_cast<uint64_t>(file_size) < kHeaderSize) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::Truncated, std::to_string(kHeaderSize) + " header bytes",
		                            std::to_string(file_size) + " file bytes"));
	}
	in.seekg(0, std::ios::beg);
	Bytes bytes(static_cast<size_t>(file_size));
	if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), "<read failed>"));
	}

	if (!std::equal(kMagic.begin(), kMagic.end(), bytes.begin())) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::BadMagic, std::string(kMagic.begin(), kMagic.end()),
		                            std::string(bytes.begin(), bytes.begin() + kMagic.size())));
	}
	Reader header_reader {bytes.data(), bytes.size(), kMagic.size()};
	uint32_t format_version = 0;
	uint64_t stored_stamp = 0;
	uint64_t stored_checksum = 0;
	uint64_t payload_size = 0;
	uint32_t template_count = 0;
	if (!header_reader.ReadU32(format_version) || !header_reader.ReadU64(stored_stamp) ||
	    !header_reader.ReadU64(stored_checksum) || !header_reader.ReadU64(payload_size) ||
	    !header_reader.ReadU32(template_count)) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::Truncated, std::to_string(kHeaderSize) + " header bytes",
		                            std::to_string(file_size) + " file bytes"));
	}
	if (format_version != kFormatVersion) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::UnsupportedFormatVersion,
		                            std::to_string(kFormatVersion), std::to_string(format_version)));
	}
	if (payload_size != bytes.size() - kHeaderSize) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::Truncated,
		                            std::to_string(payload_size) + " payload bytes",
		                            std::to_string(bytes.size() - kHeaderSize) + " payload bytes"));
	}
	const uint8_t* payload_data = bytes.data() + kHeaderSize;
	if (PayloadChecksum(payload_data, static_cast<size_t>(payload_size)) != stored_checksum) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::ChecksumMismatch,
		                            std::to_string(stored_checksum), "<payload does not match checksum>"));
	}

	std::vector<CommandTemplate> templates;
	Reader payload_reader {payload_data, static_cast<size_t>(payload_size), 0};
	if (!DeserializePayload(payload_reader, template_count, templates)) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::Malformed, "well-formed payload",
		                            "<bounds/enum violation in checksummed payload>"));
	}

	TemplateStoreResult result;
	if (stored_stamp != expected.recompiler_stamp) {
		result.mismatches.push_back(FileMismatch(TemplateStoreMismatchReason::RecompilerMismatch,
		                                         std::to_string(expected.recompiler_stamp),
		                                         std::to_string(stored_stamp)));
	}
	for (size_t i = 0; i < templates.size(); ++i) {
		const TemplateKey& key = templates[i].key;
		if (key.device_tag != expected.device_tag) {
			result.mismatches.push_back(TemplateStoreMismatch{TemplateStoreMismatchReason::DeviceMismatch, i,
			                                                  expected.device_tag, key.device_tag});
		}
		if (key.driver_tag != expected.driver_tag) {
			result.mismatches.push_back(TemplateStoreMismatch{TemplateStoreMismatchReason::DriverMismatch, i,
			                                                  expected.driver_tag, key.driver_tag});
		}
		if (key.feature_set_tag != expected.feature_set_tag ||
		    key.feature_set_version != expected.feature_set_version) {
			result.mismatches.push_back(TemplateStoreMismatch{
			    TemplateStoreMismatchReason::FeatureSetMismatch, i,
			    FeatureString(expected.feature_set_tag, expected.feature_set_version),
			    FeatureString(key.feature_set_tag, key.feature_set_version)});
		}
	}
	if (!result.mismatches.empty()) {
		result.ok = false; // templates stay empty: stale stores are never handed back
		return result;
	}
	result.ok       = true;
	result.templates = std::move(templates);
	return result;
}

void TemplateStore::Upsert(CommandTemplate tmpl) {
	for (CommandTemplate& existing : templates_) {
		if (existing.key == tmpl.key) {
			existing = std::move(tmpl);
			return;
		}
	}
	templates_.push_back(std::move(tmpl));
}

const CommandTemplate* TemplateStore::Find(const TemplateKey& key) const noexcept {
	for (const CommandTemplate& tmpl : templates_) {
		if (tmpl.key == key) return &tmpl;
	}
	return nullptr;
}

CommandTemplate* TemplateStore::Find(const TemplateKey& key) noexcept {
	for (CommandTemplate& tmpl : templates_) {
		if (tmpl.key == key) return &tmpl;
	}
	return nullptr;
}

TemplateStoreResult TemplateStore::LoadFromDisk(const std::filesystem::path& path,
                                                const TemplateStoreExpectations& expected) {
	TemplateStoreResult result = LoadTemplateStore(path, expected);
	if (result.ok) templates_ = result.templates;
	return result;
}

} // namespace Libs::Graphics::NativeBackend
