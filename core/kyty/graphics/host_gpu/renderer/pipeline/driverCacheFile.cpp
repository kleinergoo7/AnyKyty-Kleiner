#include "graphics/host_gpu/renderer/pipeline/driverCacheFile.h"

#include "common/common.h"
#include "common/file.h"

#include <algorithm>
#include <chrono>
#include <fmt/format.h>
#include <limits>
#include <string>
#include <system_error>
#include <xxhash.h>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <process.h>
#else
#include <unistd.h>
#endif

namespace Libs::Graphics::DriverCacheFile {

namespace {

uint64_t ChunkSize(uint64_t chunk) {
	return std::clamp<uint64_t>(chunk, 1, std::numeric_limits<uint32_t>::max());
}

uint64_t ProcessId() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	return static_cast<uint64_t>(_getpid());
#else
	return static_cast<uint64_t>(getpid());
#endif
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

bool WriteAll(Common::File& file, const void* data, uint64_t size, uint64_t chunk, uint64_t& unflushed) {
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
		unflushed += part;
		if (unflushed >= FlushBytes) {
			if (!file.Flush()) {
				return false;
			}
			unflushed = 0;
		}
	}
	return true;
}

}

ReadResult Read(const std::filesystem::path& path, std::string_view signature, Payload& payload,
                const std::function<void(size_t)>& allocated, uint64_t chunk) {
	payload = {};
	Common::File   file(path, Common::File::Mode::Read);
	const uint64_t file_size = file.IsInvalid() ? 0 : file.Size();
	const uint64_t prefix    = signature.size() + sizeof(uint64_t);
	if (file_size < prefix || file_size - prefix > std::numeric_limits<size_t>::max()) {
		file.Close();
		return ReadResult::InvalidSize;
	}
	std::string cached_signature(signature.size(), '\0');
	uint64_t    payload_hash = 0;
	if (!ReadAll(file, cached_signature.data(), cached_signature.size(), chunk) || cached_signature != signature ||
	    !ReadAll(file, &payload_hash, sizeof(payload_hash), chunk)) {
		file.Close();
		return ReadResult::Mismatch;
	}
	const auto size = static_cast<size_t>(file_size - prefix);
	auto       data = std::make_unique_for_overwrite<uint8_t[]>(size);
	if (allocated) {
		allocated(size);
	}
	const bool read = ReadAll(file, data.get(), size, chunk);
	file.Close();
	if (!read || XXH3_64bits(data.get(), size) != payload_hash) {
		return ReadResult::Mismatch;
	}
	payload = {.data = std::move(data), .size = size, .hash = payload_hash};
	return ReadResult::Loaded;
}

WriteResult Write(const std::filesystem::path& path, std::string_view signature, std::span<const uint8_t> payload,
                  uint64_t chunk, std::optional<uint64_t> precomputed_hash) {
	std::error_code error;
	const auto      space = std::filesystem::space(path.parent_path(), error);
	if (!error && space.available < signature.size() + sizeof(uint64_t) + payload.size() + SpaceMargin) {
		return WriteResult::NoSpace;
	}
	std::string prefix(signature);
	const auto  payload_hash = precomputed_hash.value_or(XXH3_64bits(payload.data(), payload.size()));
	prefix.append(reinterpret_cast<const char*>(&payload_hash), sizeof(payload_hash));
	auto temp_path = path;
	temp_path += fmt::format(".{}.{}.tmp", ProcessId(),
	                         std::chrono::steady_clock::now().time_since_epoch().count());
	Common::File file;
	uint64_t     unflushed = 0;
	bool         written   = file.Create(temp_path) && WriteAll(file, prefix.data(), prefix.size(), chunk, unflushed) &&
	               WriteAll(file, payload.data(), payload.size(), chunk, unflushed) && file.Flush();
	file.Close();
	if (written) {
		std::filesystem::rename(temp_path, path, error);
		written = !error;
	}
	if (!written) {
		std::filesystem::remove(temp_path, error);
		return WriteResult::Failed;
	}
	return WriteResult::Written;
}

}
