// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors
// CPU-only smoke test for libpkgstream.so. No package file, no GPU, no app.
// Pass criteria:
//   - opening a missing package returns 0 (never throws across the C ABI)
//   - null/invalid arguments return 0 and read returns 0
//   - pure helper pkg_stream_name_matches still folds case

#include "pkgstream.h"

#include <cstdint>
#include <cstdio>

int main() {
	int failures = 0;
	auto check = [&failures](bool ok, const char* name) {
		std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
		if (!ok) ++failures;
	};

	check(pkg_stream_open("/nonexistent/path/to/package.pkg") == 0,
	      "open missing package returns 0");
	check(pkg_stream_open(nullptr) == 0, "open null path returns 0");

	uint32_t handle = 0;
	int      is_dir = 0;
	uint64_t size   = 0;
	check(pkg_stream_lookup(nullptr, &handle, &is_dir, &size) == 0,
	      "lookup null path returns 0");
	check(pkg_stream_lookup("", nullptr, &is_dir, &size) == 0,
	      "lookup null handle returns 0");
	check(pkg_stream_lookup("", &handle, nullptr, &size) == 0,
	      "lookup null is_dir returns 0");
	check(pkg_stream_lookup("", &handle, &is_dir, nullptr) == 0,
	      "lookup null size returns 0");
	check(pkg_stream_lookup("", &handle, &is_dir, &size) == 0,
	      "lookup without open returns 0");

	char buffer[16] = {};
	check(pkg_stream_read(0, 0, buffer, sizeof(buffer)) == 0,
	      "read without open returns 0");
	check(pkg_stream_read(0, 0, nullptr, sizeof(buffer)) == 0,
	      "read null buffer returns 0");

	check(pkg_stream_list(0, nullptr, nullptr) == 0,
	      "list null callback returns 0");
	check(pkg_stream_list_path(nullptr, nullptr, nullptr) == 0,
	      "list_path null callback returns 0");

	check(pkg_stream_name_matches("EBOOT.BIN", "eboot.bin") == 1,
	      "name_matches folds case");
	check(pkg_stream_name_matches("a", "b") == 0, "name_matches rejects mismatch");
	check(pkg_stream_name_matches(nullptr, "b") == 0,
	      "name_matches null returns 0");

	if (failures == 0) {
		std::printf("ALL CPU TESTS PASSED\n");
		return 0;
	}
	std::printf("%d TEST(S) FAILED\n", failures);
	return 1;
}
