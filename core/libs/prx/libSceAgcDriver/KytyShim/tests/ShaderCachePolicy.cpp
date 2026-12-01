#include "ShaderCachePolicy.hpp"

#include <cstdio>

int main() {
    constexpr struct {
        const char* disabled;
        bool expected;
    } cases[] = {
        {nullptr, true},
        {"", true},
        {"0", true},
        {"1", false},
        {"00", false},
        {"off", false},
    };
    for (const auto& entry : cases) {
        if (KytyShim::ResolveShaderCacheEnabled(true, entry.disabled) != entry.expected ||
            KytyShim::ResolveShaderCacheEnabled(false, entry.disabled)) {
            std::fprintf(stderr, "shader cache policy differs for ANYPS5_NO_SHADER_CACHE=%s\n",
                         entry.disabled == nullptr ? "(unset)" : entry.disabled);
            return 1;
        }
    }

    constexpr struct {
        bool        shaderCacheEnabled;
        bool        graphicsDebugDump;
        bool        persistentPipelineCache;
        const char* diskCacheEnabledEnv;
        const char* diskCachePathEnv;
        bool        expected;
    } isolationCases[] = {
        {true, false, true, nullptr, nullptr, true},
        {false, false, true, nullptr, nullptr, false},
        {true, true, true, nullptr, nullptr, false},
        {true, false, false, nullptr, nullptr, false},
        {true, false, true, "0", nullptr, false},
        {true, false, true, "1", nullptr, true},
        {true, false, true, nullptr, "/custom", false},
        {true, false, true, nullptr, "", true},
    };
    for (const auto& entry : isolationCases) {
        if (KytyShim::ShouldIsolateDriverShaderDiskCache(entry.shaderCacheEnabled, entry.graphicsDebugDump,
                                                         entry.persistentPipelineCache, entry.diskCacheEnabledEnv,
                                                         entry.diskCachePathEnv) != entry.expected) {
            std::fprintf(stderr,
                         "driver disk cache isolation differs (cache=%d dump=%d persist=%d disk=%s path=%s)\n",
                         entry.shaderCacheEnabled ? 1 : 0, entry.graphicsDebugDump ? 1 : 0,
                         entry.persistentPipelineCache ? 1 : 0,
                         entry.diskCacheEnabledEnv == nullptr ? "(unset)" : entry.diskCacheEnabledEnv,
                         entry.diskCachePathEnv == nullptr ? "(unset)" : entry.diskCachePathEnv);
            return 1;
        }
    }
}
