#include "graphics/host_gpu/renderer/pipeline/driverCacheFile.h"

#include "common/file.h"

#include <algorithm>
#include <limits>
#include <string>
#include <system_error>
#include <xxhash.h>

namespace Libs::Graphics::DriverCacheFile {

namespace {

uint64_t ChunkSize(uint64_t chunk) {
	return std::clamp<uint64_t>(chunk, 1, std::numeric_limits<uint32_t>::max());
}

bool ReadAll(Common::File& file, void* data, uint64_t size, uint64_t chunk) {
	auto*      bytes = static_cast<uint8_t*>(data);
	const auto step  = ChunkSize(chunk);
	while (size != 0) {
		const auto part = static_cast<uint32_t>(std::min(size, step));
		uint32_t   done = 0;
		file.Read(bytes, part, &done);
		if (done != part) {
			return false;
		}
		bytes += part;
		size -= part;
	}
	return true;
}

bool WriteAll(Common::File& file, const void* data, uint64_t size, uint64_t chunk) {
	const auto* bytes = static_cast<const uint8_t*>(data);
	const auto  step  = ChunkSize(chunk);
	while (size != 0) {
		const auto part = static_cast<uint32_t>(std::min(size, step));
		uint32_t   done = 0;
		file.Write(bytes, part, &done);
		if (done != part) {
			return false;
		}
		bytes += part;
		size -= part;
	}
	return true;
}

}

ReadResult Read(const std::filesystem::path& path, std::string_view signature, std::vector<uint8_t>& payload,
                const std::function<void(size_t)>& allocated, uint64_t chunk) {
	payload.clear();
	Common::File   file(path, Common::File::Mode::Read);
	const uint64_t file_size = file.IsInvalid() ? 0 : file.Size();
	const uint64_t prefix    = signature.size() + sizeof(uint64_t);
	if (file_size < prefix || file_size - prefix > payload.max_size()) {
		if (!file.IsInvalid()) {
			file.Close();
		}
		return ReadResult::InvalidSize;
	}
	std::string cached_signature(signature.size(), '\0');
	uint64_t    payload_hash = 0;
	payload.resize(file_size - prefix);
	if (allocated) {
		allocated(payload.capacity());
	}
	const bool read = ReadAll(file, cached_signature.data(), cached_signature.size(), chunk) &&
	                  ReadAll(file, &payload_hash, sizeof(payload_hash), chunk) &&
	                  ReadAll(file, payload.data(), payload.size(), chunk);
	file.Close();
	if (!read || cached_signature != signature || XXH3_64bits(payload.data(), payload.size()) != payload_hash) {
		payload.clear();
		return ReadResult::Mismatch;
	}
	return ReadResult::Loaded;
}

bool Write(const std::filesystem::path& path, std::string_view signature, std::span<const uint8_t> payload,
           uint64_t chunk) {
	std::string prefix(signature);
	const auto  payload_hash = XXH3_64bits(payload.data(), payload.size());
	prefix.append(reinterpret_cast<const char*>(&payload_hash), sizeof(payload_hash));
	auto temp_path = path;
	temp_path += ".tmp";
	Common::File file;
	bool         written = false;
	if (file.Create(temp_path)) {
		written = WriteAll(file, prefix.data(), prefix.size(), chunk) &&
		          WriteAll(file, payload.data(), payload.size(), chunk);
	}
	written = !file.IsInvalid() && file.Flush() && written;
	if (!file.IsInvalid()) {
		file.Close();
	}
	std::error_code error;
	if (written) {
		std::filesystem::rename(temp_path, path, error);
	}
	if (!written || error) {
		std::error_code ignored;
		std::filesystem::remove(temp_path, ignored);
		return false;
	}
	return true;
}

}
