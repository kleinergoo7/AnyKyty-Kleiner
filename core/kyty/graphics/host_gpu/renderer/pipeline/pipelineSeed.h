#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace Libs::Graphics {

// Supported manifest seed file names. The seed may only describe the current
// title/version; a different APP_VER's recipes are not compatible and are
// rejected rather than silently mixed into the current cache.
[[nodiscard]] inline bool ManifestSeedNameAllowed(const std::filesystem::path& file, const std::string& title,
                                                  const std::string& stem) {
	if (title.empty() || stem.empty()) return false;
	const auto name = file.filename().string();
	return name == stem + ".kpm" || name == title + ".kpm" || name == stem + ".shared.kpm" ||
	       name == stem + ".compute.kpm" || name == stem + ".graphics.kpm";
}

// The normal cache is authoritative. A seed is consulted only when the normal
// binary path does not exist; an existing (even corrupt) normal file is never
// silently replaced by a seed. The caller keeps the normal path for captures
// and saves, so a seed is read-only.
[[nodiscard]] inline std::filesystem::path SelectBinarySeedPath(const std::filesystem::path& normal,
                                                               const std::filesystem::path& candidate) {
	std::error_code error;
	if (!normal.empty() && std::filesystem::is_regular_file(normal, error)) return normal;
	if (!candidate.empty() && candidate != normal && std::filesystem::is_regular_file(candidate, error)) {
		return candidate;
	}
	return normal;
}

} // namespace Libs::Graphics
