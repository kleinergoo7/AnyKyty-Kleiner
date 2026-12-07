// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors
#include "pkgstream.h"

#include "common/pkg/pkgImageReader.h"
#include "common/pkg/packageSource.h"
#include "common/pkg/ps5Package.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

struct State {
	std::mutex                     mutex;
	std::shared_ptr<Common::Pkg::PackageSource> source;
	std::shared_ptr<Common::Pkg::PkgImageReader> reader;
	std::map<uint32_t, std::string> paths;
	bool opened = false;
};

State& Get() {
	static State state;
	return state;
}

bool FoldEqual(const char* a, const char* b) {
	if (a == nullptr || b == nullptr) return false;
	while (*a != '\0' && *b != '\0') {
		if (std::tolower(static_cast<unsigned char>(*a)) !=
		    std::tolower(static_cast<unsigned char>(*b))) return false;
		++a; ++b;
	}
	return *a == '\0' && *b == '\0';
}

} // namespace

extern "C" {

int pkg_stream_open(const char* path) {
	try {
		if (path == nullptr) return 0;
		auto& state = Get();
		std::lock_guard lock(state.mutex);
		if (state.opened) return 1;
		std::string error;
		auto source = Common::Pkg::PackageSource::Open(path, &error);
		if (!source) {
			std::fprintf(stderr, "pkg_stream_open(%s): source failed: %s\n", path, error.c_str());
			return 0;
		}
		std::shared_ptr<Common::Pkg::PackageSource> shared(std::move(source));
		auto package = Common::Pkg::Ps5Package::Open(shared);
		if (!package) {
			std::fprintf(stderr, "pkg_stream_open(%s): not a PS5 package\n", path);
			return 0;
		}
		auto reader = Common::Pkg::PkgImageReader::Open(std::move(package), &error);
		if (!reader) {
			std::fprintf(stderr, "pkg_stream_open(%s): image reader failed: %s\n", path, error.c_str());
			return 0;
		}
		state.source = std::move(shared);
		state.reader = std::move(reader);
		state.opened = true;
		return 1;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "pkg_stream_open(%s): %s\n", path != nullptr ? path : "(null)", error.what());
		return 0;
	} catch (...) {
		std::fprintf(stderr, "pkg_stream_open(%s): unknown failure\n", path != nullptr ? path : "(null)");
		return 0;
	}
}

int pkg_stream_lookup(const char* path, uint32_t* handle, int* is_dir, uint64_t* size) {
	try {
		if (path == nullptr || handle == nullptr || is_dir == nullptr || size == nullptr) return 0;
		auto& state = Get();
		std::lock_guard lock(state.mutex);
		if (!state.opened) return 0;
		auto found = state.reader->Find(path);
		if (!found) return 0;
		*handle = found->id;
		*is_dir = found->is_file ? 0 : 1;
		*size   = found->is_file ? found->size : 0;
		state.paths[found->id] = path;
		return 1;
	} catch (...) {
		return 0;
	}
}

uint64_t pkg_stream_read(uint32_t handle, uint64_t offset, void* buffer, uint64_t length) {
	try {
		auto& state = Get();
		std::lock_guard lock(state.mutex);
		if (!state.opened || buffer == nullptr) return 0;
		return state.reader->Read(handle, offset, static_cast<uint32_t>(std::min<uint64_t>(length, UINT32_MAX)),
		                          buffer);
	} catch (...) {
		return 0;
	}
}

int pkg_stream_list(uint32_t handle, pkg_stream_list_cb callback, void* user) {
	try {
		auto& state = Get();
		std::lock_guard lock(state.mutex);
		if (!state.opened || callback == nullptr) return 0;
		const auto found = state.paths.find(handle);
		if (found == state.paths.end()) return 0;
		for (const auto& entry: state.reader->List(found->second)) {
			const std::string child_path = found->second.empty() ? entry.name
			                                                    : found->second + "/" + entry.name;
			auto node = state.reader->Find(child_path);
			if (!node) continue;
			state.paths[node->id] = child_path;
			callback(user, entry.name.c_str(), entry.is_file ? 0 : 1, node->id,
			         entry.is_file ? node->size : 0);
		}
		return 1;
	} catch (...) {
		return 0;
	}
}

int pkg_stream_list_path(const char* path, pkg_stream_list_cb callback, void* user) {
	uint32_t handle = 0;
	int      is_dir = 0;
	uint64_t size   = 0;
	if (!pkg_stream_lookup(path == nullptr ? "" : path, &handle, &is_dir, &size)) return 0;
	return is_dir && pkg_stream_list(handle, callback, user);
}

int pkg_stream_name_matches(const char* left, const char* right) {
	return FoldEqual(left, right) ? 1 : 0;
}

} // extern "C"
