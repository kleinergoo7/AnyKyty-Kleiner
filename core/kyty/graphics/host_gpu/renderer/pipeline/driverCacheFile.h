#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

namespace Libs::Graphics::DriverCacheFile {

inline constexpr uint64_t ChunkBytes = uint64_t {1} << 30u;

enum class ReadResult { Loaded, InvalidSize, Mismatch };

ReadResult Read(const std::filesystem::path& path, std::string_view signature, std::vector<uint8_t>& payload,
                const std::function<void(size_t)>& allocated = {}, uint64_t chunk = ChunkBytes);

bool Write(const std::filesystem::path& path, std::string_view signature, std::span<const uint8_t> payload,
           uint64_t chunk = ChunkBytes);

}
