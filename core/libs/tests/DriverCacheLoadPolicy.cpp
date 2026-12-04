#include "graphics/host_gpu/renderer/pipeline/driverCacheLoadPolicy.h"

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <source_location>

using Libs::Graphics::ClassifyDriverCacheLoad;
using Libs::Graphics::DriverCacheLoadAction;
using Libs::Graphics::DriverCacheLoadPolicy;

namespace {

void Require(bool condition, std::source_location location = std::source_location::current()) {
	if (!condition) {
		std::fprintf(stderr, "driver cache load policy check failed at %s:%u\n", location.file_name(),
		             static_cast<unsigned>(location.line()));
		std::abort();
	}
}

} // namespace

int main() {
	Require(ClassifyDriverCacheLoad(0, {.limit = 0}) == DriverCacheLoadAction::SkipDisabled);
	Require(ClassifyDriverCacheLoad(1024, {.limit = 0}) == DriverCacheLoadAction::SkipDisabled);
	Require(ClassifyDriverCacheLoad(1024, {.limit = 1024}) == DriverCacheLoadAction::Load);
	Require(ClassifyDriverCacheLoad(1025, {.limit = 1024}) == DriverCacheLoadAction::SkipOversize);
	Require(ClassifyDriverCacheLoad(0, {.limit = 1024}) == DriverCacheLoadAction::Load);
	// The 1.48 GB warmed cache against the safe 768 MiB budget used by run-env-safe.sh.
	Require(ClassifyDriverCacheLoad(1483101416ULL, {.limit = 768ULL << 20u}) ==
	        DriverCacheLoadAction::SkipOversize);
	// The known-good 202 MB replacement fits a 512 MiB load limit.
	Require(ClassifyDriverCacheLoad(202131020ULL, {.limit = 512ULL << 20u}) == DriverCacheLoadAction::Load);
	std::printf("driver cache load policy: ok\n");
	return 0;
}
