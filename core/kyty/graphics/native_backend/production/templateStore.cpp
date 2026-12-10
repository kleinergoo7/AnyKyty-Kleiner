#include "graphics/native_backend/production/templateStore.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <fstream>
#include <limits>
#include <utility>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Libs::Graphics::NativeBackend {
namespace {

constexpr std::array<char, 8> kMagic {'K', 'Y', 'T', 'Y', 'T', 'P', 'L', '1'};
constexpr uint32_t            kFormatVersion = 1;
constexpr uint32_t            kMaxStringBytes = 1u << 20; // sanity cap for corrupt lengths
constexpr uint64_t            kMaxStoreBytes  = 64ull << 20; // whole-file cap, checked before allocating
constexpr uint32_t            kMaxStoredTemplates       = 4096; // generous: production stores hold a handful
constexpr uint32_t            kMaxBindingsPerTemplate   = 1024;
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
	if (templates.size() > kMaxStoredTemplates) return false;
	for (size_t t = 0; t < templates.size(); ++t) {
		const CommandTemplate& tmpl = templates[t];
		// Duplicate keys would make Find() ambiguous and the written store
		// unloadable (load rejects duplicates); fail before writing anything.
		for (size_t u = 0; u < t; ++u) {
			if (templates[u].key == tmpl.key) return false;
		}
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
		// TEMPLATE-FIX-A: mirror the load-side per-template cap
		// (DeserializePayload rejects binding_count > kMaxBindingsPerTemplate)
		// so a save can never produce a store this build would refuse to load.
		if (tmpl.bindings.size() > kMaxBindingsPerTemplate) return false; // TEMPLATE-FIX-A
		AppendU32(payload, static_cast<uint32_t>(tmpl.bindings.size()));
		for (const BindingRequirement& binding : tmpl.bindings) {
			// Mirror the load-side enum rejection here so a save can never
			// produce a store this build would refuse to load back.
			if ((static_cast<uint32_t>(binding.access) & ~0x3u) != 0 ||
			    binding.required_owner > BackendOwner::SharedRead) {
				return false;
			}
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
	if (template_count > kMaxStoredTemplates) return false;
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
		if (!reader.ReadU32(binding_count) || binding_count > kMaxBindingsPerTemplate) return false;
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
		// Duplicate keys are ambiguous for Find()/Upsert(); reject the store.
		for (const CommandTemplate& existing : templates) {
			if (existing.key == tmpl.key) return false;
		}
		templates.push_back(std::move(tmpl));
	}
	return reader.Remaining() == 0;
}

std::string FeatureString(const std::string& tag, uint64_t version) {
	return tag + "@" + std::to_string(version);
}

long long CurrentProcessId() noexcept {
#if defined(_WIN32)
	return static_cast<long long>(::_getpid());
#else
	return static_cast<long long>(::getpid());
#endif
}

bool WriteAllFd(int fd, const uint8_t* data, size_t size) noexcept {
	size_t written = 0;
	while (written < size) {
#if defined(_WIN32)
		const size_t   remaining = size - written;
		const unsigned int want  = static_cast<unsigned int>(remaining > (1u << 30) ? (1u << 30) : remaining);
		const int      chunk     = ::_write(fd, data + written, want);
		if (chunk <= 0) return false;
		written += static_cast<size_t>(chunk);
#else
		const ssize_t chunk = ::write(fd, data + written, size - written);
		if (chunk < 0) {
			if (errno == EINTR) continue;
			return false;
		}
		if (chunk == 0) return false; // no progress on a regular file: do not spin
		written += static_cast<size_t>(chunk);
#endif
	}
	return true;
}

bool FsyncFd(int fd) noexcept {
#if defined(_WIN32)
	return ::_commit(fd) == 0;
#else
	while (::fsync(fd) != 0) {
		if (errno != EINTR) return false;
	}
	return true;
#endif
}

bool CloseFd(int fd) noexcept {
#if defined(_WIN32)
	return ::_close(fd) == 0;
#else
	return ::close(fd) == 0;
#endif
}

// Best-effort sync of the directory holding `file_path` so the rename that
// published it survives power loss. POSIX only; on Windows there is no
// directory flush here (file contents were synced via _commit), so this is
// a no-op. Callers must not fail a completed save on this result.
void FsyncDirectoryBestEffort(const std::filesystem::path& file_path) {
#if !defined(_WIN32)
	std::filesystem::path dir = file_path.parent_path();
	if (dir.empty()) dir = ".";
	const int fd = ::open(dir.string().c_str(), O_RDONLY);
	if (fd < 0) return;
	(void)FsyncFd(fd);
	(void)::close(fd);
#else
	(void)file_path;
#endif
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

	// Unique tmp name ("<path>.tmp.<pid>.<seq>") created O_EXCL: a fixed
	// "<path>.tmp" would let two processes clobber each other's in-flight save.
	static std::atomic<uint64_t> tmp_sequence{0};
	const long long              pid = CurrentProcessId();
	int                          fd  = -1;
	std::filesystem::path        tmp_path;
	for (int attempt = 0; attempt < 16 && fd < 0; ++attempt) {
		const uint64_t sequence = tmp_sequence.fetch_add(1, std::memory_order_relaxed);
		tmp_path                = path;
		tmp_path += ".tmp." + std::to_string(pid) + "." + std::to_string(sequence);
#if defined(_WIN32)
		fd = ::_wopen(tmp_path.wstring().c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
		fd = ::open(tmp_path.string().c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
#endif
		if (fd < 0 && errno != EEXIST) {
			return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), "<open failed>"));
		}
	}
	if (fd < 0) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), "<tmp exists>"));
	}
	// Sync contents before publishing: without this, power loss after the
	// rename could leave a torn store instead of the previous good one.
	const auto discard_tmp = [&]() {
		std::error_code ignored;
		std::filesystem::remove(tmp_path, ignored);
	};
	if (!WriteAllFd(fd, header.data(), header.size()) || !WriteAllFd(fd, payload.data(), payload.size())) {
		(void)CloseFd(fd);
		discard_tmp();
		return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), "<write failed>"));
	}
	if (!FsyncFd(fd)) {
		(void)CloseFd(fd);
		discard_tmp();
		return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), "<fsync failed>"));
	}
	if (!CloseFd(fd)) {
		discard_tmp(); // fd already close-attempted: do not close again
		return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), "<close failed>"));
	}
	std::error_code ec;
	std::filesystem::rename(tmp_path, path, ec);
	if (ec) {
		discard_tmp();
		return Failure(FileMismatch(TemplateStoreMismatchReason::IoError, path.string(), ec.message()));
	}
	// A directory-sync failure must not fail the save: the new store is
	// already published, so IoError would falsely imply the old one is intact.
	FsyncDirectoryBestEffort(path);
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
	if (static_cast<uint64_t>(file_size) > kMaxStoreBytes) {
		return Failure(FileMismatch(TemplateStoreMismatchReason::Malformed,
		                            "<= " + std::to_string(kMaxStoreBytes) + " store bytes",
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
	// TEMPLATE-FIX-A2: reject oversized templates as a no-op (Upsert
	// signature is void; do not change it -- callers in vulkanBackend
	// rely on it). The serialize cap in SerializePayload stays as the
	// backstop for templates that reach disk by any other route.
	if (tmpl.bindings.size() > kMaxBindingsPerTemplate) return; // TEMPLATE-FIX-A2
	const std::lock_guard lock(mutex_);
	for (CommandTemplate& existing : templates_) {
		if (existing.key == tmpl.key) {
			existing = std::move(tmpl);
			return;
		}
	}
	// Bounded growth: evict oldest (front) entries beyond the cap so a
	// long-lived store cannot grow without bound. Production use holds a
	// handful of templates; the cap is a sanity bound, not a working set.
	while (templates_.size() >= kMaxStoredTemplates && !templates_.empty()) {
		templates_.erase(templates_.begin());
	}
	templates_.push_back(std::move(tmpl));
}

const CommandTemplate* TemplateStore::Find(const TemplateKey& key) const noexcept {
	const std::lock_guard lock(mutex_);
	for (const CommandTemplate& tmpl : templates_) {
		if (tmpl.key == key) return &tmpl;
	}
	return nullptr;
}

std::optional<CommandTemplate> TemplateStore::FindCopy(const TemplateKey& key) const {
	const std::lock_guard lock(mutex_);
	for (const CommandTemplate& tmpl : templates_) {
		if (tmpl.key == key) return tmpl;
	}
	return std::nullopt;
}

TemplateStoreResult TemplateStore::SaveToDisk(const std::filesystem::path& path,
                                              uint64_t recompiler_stamp) const {
	std::vector<CommandTemplate> snapshot;
	{
		const std::lock_guard lock(mutex_);
		snapshot = templates_;
	}
	return SaveTemplateStore(path, snapshot, recompiler_stamp);
}

TemplateStoreResult TemplateStore::LoadFromDisk(const std::filesystem::path& path,
                                                const TemplateStoreExpectations& expected) {
	TemplateStoreResult result = LoadTemplateStore(path, expected);
	if (result.ok) {
		const std::lock_guard lock(mutex_);
		templates_ = result.templates;
	}
	return result;
}

} // namespace Libs::Graphics::NativeBackend
