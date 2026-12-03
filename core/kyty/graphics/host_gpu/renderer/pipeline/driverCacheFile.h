#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace Libs::Graphics::DriverCacheFile {

inline constexpr uint64_t ChunkBytes  = uint64_t {1} << 30u;
inline constexpr uint64_t FlushBytes  = uint64_t {256} << 20u;
inline constexpr uint64_t SpaceMargin = uint64_t {1} << 30u;

struct Payload {
	std::unique_ptr<uint8_t[]> data;
	size_t                     size = 0;
	uint64_t                   hash = 0;

	[[nodiscard]] std::span<const uint8_t> Bytes() const { return {data.get(), size}; }
};

enum class ReadResult { Loaded, InvalidSize, Mismatch };
enum class WriteResult { Written, NoSpace, Failed };

ReadResult Read(const std::filesystem::path& path, std::string_view signature, Payload& payload,
                const std::function<void(size_t)>& allocated = {}, uint64_t chunk = ChunkBytes);

WriteResult Write(const std::filesystem::path& path, std::string_view signature, std::span<const uint8_t> payload,
                  uint64_t chunk = ChunkBytes, std::optional<uint64_t> precomputed_hash = std::nullopt);

}
