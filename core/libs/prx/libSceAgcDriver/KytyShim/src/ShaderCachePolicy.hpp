#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_KYTYSHIM_SRC_SHADERCACHEPOLICY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_KYTYSHIM_SRC_SHADERCACHEPOLICY_HPP

#include <string_view>

namespace KytyShim {

inline constexpr std::string_view kDriverShaderDiskCacheSubdir = "nv-glcache";
inline constexpr std::string_view kDriverShaderDiskCacheAppName = "anyps5-kyty";
inline constexpr std::string_view kDriverShaderDiskCacheSizeBytes = "17179869184";
inline constexpr std::string_view kDriverShaderDiskCacheSkipCleanup = "1";

inline constexpr bool ResolveShaderCacheEnabled(bool enabled, const char* disabled) {
    return enabled && (disabled == nullptr || *disabled == '\0' || std::string_view(disabled) == "0");
}

inline constexpr bool ShouldIsolateDriverShaderDiskCache(
    bool shaderCacheEnabled, bool graphicsDebugDump, bool persistentPipelineCache,
    const char* diskCacheEnabledEnv, const char* diskCachePathEnv) {
    if (!shaderCacheEnabled || graphicsDebugDump || !persistentPipelineCache) return false;
    if (diskCacheEnabledEnv != nullptr && std::string_view(diskCacheEnabledEnv) == "0") return false;
    if (diskCachePathEnv != nullptr && *diskCachePathEnv != '\0') return false;
    return true;
}

}

#endif
