// Link-only stubs for the ANYPS5_KYTY macro-variant of the production test
// (native_backend_production_anyps5_tests, see CMakeLists.txt in this
// directory). These definitions exist ONLY to link the standalone test
// binary; they are never shipped and must never be linked into kyty_gpu
// (the real implementations live in memoryTracker.cpp, bufferCache.cpp,
// guestMirror.cpp and vulkanCommon.cpp, so linking this TU there would
// duplicate every symbol below).
//
// The whole TU is guarded by NATIVE_BACKEND_PRODUCTION_ANYPS5_TEST_MAIN,
// which only the variant target defines. core/kyty globs graphics/**/*.cpp
// into kyty_gpu, where this TU is therefore empty -- the same pattern as
// the other test TUs in this directory.
//
// None of these stubs is exercised by the GPU-free test paths (the test
// uses the form-3 factory with fake/null queries, and a null-device
// VulkanTimelineSemaphore that returns before any dispatch call):
//   * MemoryTracker::IsRegion{Cpu,Gpu}Modified -- only reached via the
//     form-1 factory's MemoryTrackerDirtyQuery, which the test never
//     constructs (the wrappers also guard null/invalid ranges first).
//   * BufferCache::IsRegion{Cpu,Gpu}Modified -- only reached via the
//     form-2 factory's BufferCacheDirtyQuery, likewise never constructed.
//   * GuestMirror::Ready -- only reached via GuestMirrorResidencyQuery
//     over a non-null mirror; the test passes a null mirror query.
//   * vk::detail::defaultDispatchLoaderDynamic storage -- referenced by
//     the VulkanTimelineSemaphore methods compiled into timelineSync.cpp;
//     with a null device none of them dereferences the dispatcher.
// They return false exactly as the temporary TESTS-S3 verification stubs
// did; a call landing here would mean the test grew a path it must not
// take in this GPU-free binary. (MayBeGpuModified / Holds /
// GetGuestMirror need no stubs: they are inline in their headers.)

#if defined(NATIVE_BACKEND_PRODUCTION_ANYPS5_TEST_MAIN)

#include "graphics/host_gpu/vulkanCommon.h"

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE

#include "graphics/host_gpu/memoryTracker.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/guestMirror.h"

namespace Libs::Graphics {

// Non-const, matching memoryTracker.h; real body in memoryTracker.cpp.
bool MemoryTracker::IsRegionCpuModified(uint64_t, uint64_t) { return false; }
bool MemoryTracker::IsRegionGpuModified(uint64_t, uint64_t) { return false; }

// Non-const, matching bufferCache.h; real body in bufferCache.cpp.
bool BufferCache::IsRegionCpuModified(uint64_t, uint64_t) { return false; }
bool BufferCache::IsRegionGpuModified(uint64_t, uint64_t) { return false; }

// const noexcept, matching guestMirror.h; real body in guestMirror.cpp.
bool GuestMirror::Ready(uint64_t, uint64_t) const noexcept { return false; }

} // namespace Libs::Graphics

#endif // defined(NATIVE_BACKEND_PRODUCTION_ANYPS5_TEST_MAIN)
