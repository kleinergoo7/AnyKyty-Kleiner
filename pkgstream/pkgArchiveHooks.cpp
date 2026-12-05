// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors
// Minimal Common archive/file surface for the standalone libpkgstream build.
//
// The vendored pkg backends reference four Common helpers that normally live
// in core/kyty/common/archive.cpp and file.cpp (plus their platform/sys
// layers and the ZArchive third-party library):
//   - Common::OpenArchive / Common::MakeArchivePath (overlay + identity)
//   - Common::File::GetInfo / Common::File::GetTimes (layer fingerprinting)
//
// Pulling the full archive/file implementation would drag the emulator's
// archive stack (ZArchive, sysFileIO, platform layers) into a library that is
// specified to link only platform system libraries and stdc++ and never the emulator. This TU
// therefore implements exactly that surface, CPU-only, on top of
// std::filesystem plus PkgImageReader::OpenArchivePath for ".pkg" members.
// ".zar" archives are not supported here (IsSupportedArchive reports .pkg
// only); overlay layers outside a package return nullptr from OpenArchive,
// which the overlay reader already reports as an open failure.
//
// NOTE: this file is part of the standalone pkgstream project only. It is not
// compiled into the emulator; the emulator keeps using its own archive.cpp
// and file.cpp.

#include "common/archive.h"
#include "common/file.h"
#include "common/pkg/pkgImageReader.h"
#include "common/stringUtils.h"

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace {

bool HasPkgExtension(const std::filesystem::path& path) {
	const auto ext = Common::ToLower(path.extension().string());
	return ext == ".pkg";
}

// Archive marker: '!' preceded by a supported archive path and followed by
// end-of-string, '/' or '\\' (mirrors core/kyty/common/archive.cpp).
size_t FindPkgMarker(const std::string& native) {
	for (size_t marker = native.find('!'); marker != std::string::npos;
	     marker      = native.find('!', marker + 1)) {
		if ((marker + 1 == native.size() || native[marker + 1] == '/' ||
		     native[marker + 1] == '\\') &&
		    HasPkgExtension(std::filesystem::path(native.substr(0, marker)))) {
			return marker;
		}
	}
	return std::string::npos;
}

std::string MemberAfterMarker(const std::string& native, size_t marker) {
	std::string member = native.substr(marker + 1);
	while (!member.empty() && (member.front() == '/' || member.front() == '\\')) {
		member.erase(member.begin());
	}
	return member;
}

int64_t FileTimeToNs(const std::filesystem::file_time_type& time) {
	using namespace std::chrono;
	const auto sys = time_point_cast<system_clock::duration>(
	    time - std::filesystem::file_time_type::clock::now() +
	    system_clock::now());
	return duration_cast<nanoseconds>(sys.time_since_epoch()).count();
}

} // namespace

namespace Common {

std::filesystem::path MakeArchivePath(const std::filesystem::path& archive,
                                      const std::filesystem::path& member) {
	auto root = archive;
	root += "!";
	return member.empty() ? root : root / member.relative_path();
}

bool IsSupportedArchive(const std::filesystem::path& path) {
	return HasPkgExtension(path);
}

bool IsArchivePath(const std::filesystem::path& path) {
	return FindPkgMarker(path.string()) != std::string::npos;
}

std::filesystem::path GetArchiveHostPath(const std::filesystem::path& path) {
	const auto native = path.string();
	const auto marker = FindPkgMarker(native);
	return marker == std::string::npos ? path
	                                   : std::filesystem::path(native.substr(0, marker));
}

std::shared_ptr<ArchiveReader> OpenArchive(const std::filesystem::path& path) {
	const auto native = path.string();
	const auto marker = FindPkgMarker(native);
	if (marker != std::string::npos) {
		// Member access inside a package: open the host package, then the
		// caller resolves the member through the returned reader.
		return OpenArchive(std::filesystem::path(native.substr(0, marker)));
	}
	if (!HasPkgExtension(path)) {
		return nullptr;
	}
	return Pkg::PkgImageReader::OpenArchivePath(path);
}

std::optional<File::Info> GetArchiveInfo(const std::filesystem::path& path) {
	const auto native = path.string();
	const auto marker = FindPkgMarker(native);
	if (marker == std::string::npos) {
		return std::nullopt;
	}
	const auto reader =
	    OpenArchive(std::filesystem::path(native.substr(0, marker)));
	if (!reader) {
		return std::nullopt;
	}
	const auto entry = reader->Find(MemberAfterMarker(native, marker));
	if (!entry) {
		return std::nullopt;
	}
	return File::Info {entry->is_file, entry->size};
}

std::vector<File::DirEntry> GetArchiveDirEntries(const std::filesystem::path& path) {
	const auto native = path.string();
	const auto marker = FindPkgMarker(native);
	if (marker == std::string::npos) {
		return {};
	}
	const auto reader =
	    OpenArchive(std::filesystem::path(native.substr(0, marker)));
	if (!reader) {
		return {};
	}
	return reader->List(MemberAfterMarker(native, marker));
}

std::unique_ptr<ArchiveFile> OpenArchiveFile(const std::filesystem::path& /*path*/) {
	// Positional ArchiveFile access is an emulator facility (backed by
	// core/kyty/common/archive.cpp) and is not part of the streaming ABI.
	// The C API in pkgstream.h never opens ArchiveFile handles.
	return nullptr;
}

bool PackArchive(const std::filesystem::path& /*directory*/,
                 const std::filesystem::path& /*archive*/,
                 const std::function<bool(uint64_t done, uint64_t total)>& /*progress*/) {
	return false;
}

std::optional<File::Info> File::GetInfo(const std::filesystem::path& name) {
	if (IsArchivePath(name)) {
		return GetArchiveInfo(name);
	}
	std::error_code error;
	const auto      status = std::filesystem::status(name, error);
	if (error) {
		return std::nullopt;
	}
	const bool is_file = std::filesystem::is_regular_file(status);
	uint64_t   size    = 0;
	if (is_file) {
		size = std::filesystem::file_size(name, error);
		if (error) {
			return std::nullopt;
		}
	}
	return Info {is_file, size};
}

std::optional<File::Times> File::GetTimes(const std::filesystem::path& name) {
	const auto target = IsArchivePath(name) ? GetArchiveHostPath(name) : name;
	std::error_code error;
	const auto      write = std::filesystem::last_write_time(target, error);
	if (error) {
		return std::nullopt;
	}
	// std::filesystem exposes only the write time portably; access time is
	// reported as 0. The only consumer (overlay layer fingerprinting) uses
	// write_ns.
	const int64_t write_ns = FileTimeToNs(write);
	return Times {0, write_ns};
}

} // namespace Common
