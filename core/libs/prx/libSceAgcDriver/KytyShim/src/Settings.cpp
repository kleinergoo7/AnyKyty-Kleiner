#include "prx/libSceAgcDriver/KytyShim/src/Settings.hpp"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <string>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#ifndef _WIN32
extern char** environ;
#endif

namespace KytyShim::Settings {

namespace {

constexpr std::string_view Prefix = "KYTY_";

constexpr std::string_view Names[] = {
    "KYTY_AB",
    "KYTY_AB_SETTLE",
    "KYTY_AB_START",
    "KYTY_ADMISSION_JOB_CAP_MB",
    "KYTY_ADMISSION_RESERVE_MB",
    "KYTY_AGC_TAP",
    "KYTY_AGC_TAP_WORDS",
    "KYTY_ARGSGEN_REPLACE",
    "KYTY_ARGSGEN_SHADOW",
    "KYTY_ASYNC_PIPELINES",
    "KYTY_ASYNC_PIPELINE_THREADS",
    "KYTY_ASYNC_QUEUE_LIMIT",
    "KYTY_BUFFER_WATCH_SHADER",
    "KYTY_BUILDER_TRACE",
    "KYTY_BUILDER_TRACE_FILE",
    "KYTY_CAPTURE_QUEUED_PIPELINES",
    "KYTY_CAPTURE_READBACK_TRACE",
    "KYTY_COMMAND_BUFFER_DUMP",
    "KYTY_COMMAND_BUFFER_DUMP_FOLDER",
    "KYTY_COMPARE_WRITE_BACK",
    "KYTY_COMPILE_QUEUE_LIMIT",
    "KYTY_COMPILE_WORKERS",
    "KYTY_COMPUTE_DISPATCH_ORIGINS",
    "KYTY_COMPUTE_LOOP_ITERATIONS",
    "KYTY_COMPUTE_LOOP_ITERATIONS_TARGET",
    "KYTY_CX_OBSERVER",
    "KYTY_DEBUG_LOOP_ITERATIONS",
    "KYTY_DEFERRED_DRAIN_BUDGET",
    "KYTY_DEFERRED_PRODUCER_MAX_ENTRIES",
    "KYTY_DEFERRED_PRODUCER_MAX_TICKS",
    "KYTY_DEFERRED_REPLAY",
    "KYTY_DEFERRED_REPLAY_BUDGET",
    "KYTY_DEFERRED_REPLAY_CONSUMERS",
    "KYTY_DEFERRED_REPLAY_MAX_AGE_FRAMES",
    "KYTY_DEFERRED_REPLAY_MAX_BYTES",
    "KYTY_DEFERRED_REPLAY_MAX_RECORDS",
    "KYTY_DEP_BLOCK",
    "KYTY_DEVICE_MEMORY_REPORT",
    "KYTY_DIAG_COUNT_WORD",
    "KYTY_DIAG_LOADING",
    "KYTY_DIAG_LOADING_DUMP_DIR",
    "KYTY_DIAG_LOADING_READBACK_DIR",
    "KYTY_DIRECT_MEMORY_ALLOW_UNSAFE",
    "KYTY_DIRECT_MEMORY_MB",
    "KYTY_DIRECT_MEMORY_PAGES",
    "KYTY_DISABLE_DEVICE_MEMORY_REPORT",
    "KYTY_DLSS_FOLDER",
    "KYTY_DLSS_PRESET",
    "KYTY_DRAW_BUFFERS",
    "KYTY_DRAW_ORIGINS",
    "KYTY_DRAW_TEMPLATES",
    "KYTY_EARLY_FLIP",
    "KYTY_F32_PRODUCT_NO_CONTRACTION",
    "KYTY_FALLBACKS",
    "KYTY_FAST_TLS",
    "KYTY_FRAME_PROFILE",
    "KYTY_FRAME_PROFILE_GPU_EVERY",
    "KYTY_FRAME_PROFILE_KEEP",
    "KYTY_FSR_FOLDER",
    "KYTY_FSR_TRACE",
    "KYTY_FUZZ_PAD",
    "KYTY_FUZZ_SPIRV",
    "KYTY_FUZZ_SPIRV_DIR",
    "KYTY_GENERIC_COMPUTE_CHECK",
    "KYTY_GENERIC_COMPUTE_VARIANT",
    "KYTY_GPU_ASSISTED_VALIDATION",
    "KYTY_GPU_BREADCRUMBS",
    "KYTY_GPU_BREADCRUMBS_FILE",
    "KYTY_GPU_OP_TIMESTAMPS",
    "KYTY_GPU_PIPELINE",
    "KYTY_GPU_SPIN_US",
    "KYTY_GPU_THREAD_CPUS",
    "KYTY_GRAPHICS_DEBUG_DUMP",
    "KYTY_GUARD_PIXEL_LOOPS",
    "KYTY_GUEST_MIRROR",
    "KYTY_GUEST_MIRROR_EARLY",
    "KYTY_GUEST_MIRROR_MAX_MIB",
    "KYTY_GUEST_MIRROR_STAGING",
    "KYTY_HANG_SNAPSHOT_DIR",
    "KYTY_HDR",
    "KYTY_HOST_COPY_CALLBACK_DRAIN",
    "KYTY_HOST_COPY_UPLOAD_DRAIN",
    "KYTY_HOST_IMPORT_AUDIT",
    "KYTY_HOST_IMPORT_DMA_BUF",
    "KYTY_HOT_PAGE_WRITE_WATCH",
    "KYTY_IMAGE_HEAP_SLOT_CHECK",
    "KYTY_IMAGE_TRACE",
    "KYTY_IMAGE_TRACE_ADDR",
    "KYTY_IMAGE_TRACE_ALL",
    "KYTY_IMAGE_TRACE_DIR",
    "KYTY_IMAGE_TRACE_READBACK",
    "KYTY_IMPORT_DMABUF",
    "KYTY_IMPORT_HOST_POINTER",
    "KYTY_INDIRECT_ZERO_FORMAT_FIX",
    "KYTY_L3_BUILDER_SHADOW",
    "KYTY_L3_BUILDER_SHADOW_DATA_ADDR",
    "KYTY_L3_BUILDER_SUPPRESS",
    "KYTY_LABELS_AROUND_GPU_WRITES",
    "KYTY_LABEL_STALL_GUARD",
    "KYTY_LABEL_STALL_GUARD_MS",
    "KYTY_LEGACY_BDA_ZERO",
    "KYTY_LEGACY_INDIRECT_FORMAT",
    "KYTY_LOCK_STATS",
    "KYTY_LOCK_STATS_PERIOD",
    "KYTY_MARK_PROGRAMS",
    "KYTY_MEMORY_BUDGET_MB",
    "KYTY_MESHLET_SHADOW",
    "KYTY_MIRROR_CHECK",
    "KYTY_MIRROR_RESIDENCY_TRACE",
    "KYTY_NATIVE_BACKEND_COMPOSITE",
    "KYTY_NATIVE_BACKEND_COMPUTE",
    "KYTY_NATIVE_BACKEND_DRAW",
    "KYTY_NATIVE_BACKEND_RENDER_GRAPH",
    "KYTY_NATIVE_BACKEND_RENDER_GRAPH_REPLAY",
    "KYTY_NATIVE_RT",
    "KYTY_OCCLUSION_QUERIES",
    "KYTY_PERF_OVERLAY",
    "KYTY_PGO_DIR",
    "KYTY_PGO_DUMP_SECONDS",
    "KYTY_PGO_WRITE_SECONDS",
    "KYTY_PIPELINE_BINARIES",
    "KYTY_PIPELINE_BINARY_SEED_DIR",
    "KYTY_PIPELINE_CACHE_ALLOW_GROWTH",
    "KYTY_PIPELINE_CACHE_BUDGET_MIB",
    "KYTY_PIPELINE_CACHE_DIR",
    "KYTY_PIPELINE_CACHE_KEEP_WARMED",
    "KYTY_PIPELINE_CACHE_LOAD_MIB",
    "KYTY_PIPELINE_CACHE_ROTATE",
    "KYTY_PIPELINE_CHAIN_THREADS",
    "KYTY_PIPELINE_COMPILE_AUDIT",
    "KYTY_PIPELINE_LATE_PREPARE",
    "KYTY_PIPELINE_LATE_PREPARE_MB",
    "KYTY_PIPELINE_LIBRARIES",
    "KYTY_PIPELINE_MANIFEST",
    "KYTY_PIPELINE_MANIFEST_SEED",
    "KYTY_PIPELINE_STALL_LOG_MS",
    "KYTY_PIPELINE_WARMUP_RELEASE",
    "KYTY_PKG_DEBUG",
    "KYTY_PKG_STATS",
    "KYTY_PLAYING_DRIVER_JOBS",
    "KYTY_PLAYING_DRIVER_WORDS",
    "KYTY_PREFIXSCAN_PROBE",
    "KYTY_PREFIXSCAN_REPLACE",
    "KYTY_PREFIXSCAN_SHADOW",
    "KYTY_PRESENT_CAPTURE_DIR",
    "KYTY_PRESENT_MODE",
    "KYTY_PRINTF_DIRECTION",
    "KYTY_PRINTF_OUTPUT_FILE",
    "KYTY_PROBE_FRAME_BUDGET_MS",
    "KYTY_PROFILE",
    "KYTY_PROFILE_LOOKUP_SEGMENTS",
    "KYTY_PROGRAM_LOCK",
    "KYTY_PSSR_UPSCALER",
    "KYTY_RAGE_NATIVE_COMPOSITE",
    "KYTY_RAGE_NATIVE_COMPUTE",
    "KYTY_RAGE_NATIVE_DRAW",
    "KYTY_RAGE_NATIVE_RENDER_GRAPH",
    "KYTY_READBACK_TRACE",
    "KYTY_RECORD_PIPELINE_MANIFEST",
    "KYTY_RELAXED_SHADER_FLOAT",
    "KYTY_RENDER_GRAPH_FILE",
    "KYTY_REPLAY_AFTER_READBACK",
    "KYTY_REPLAY_GPU_PAGE_READS",
    "KYTY_RESTORE_GRAPHICS_PIPELINES",
    "KYTY_RT_ARENA_MB",
    "KYTY_RT_CHECK",
    "KYTY_RT_CHECK_PPM",
    "KYTY_RT_CHECK_STRIKES",
    "KYTY_RT_EMULATION",
    "KYTY_RT_ORACLE",
    "KYTY_RT_PREPARE_LOG",
    "KYTY_RT_RESULTS",
    "KYTY_RT_STATS",
    "KYTY_RUNTIME_TABLE_LEGACY_BUDGET",
    "KYTY_SESSION_LOG",
    "KYTY_SHADER_CACHE",
    "KYTY_SHADER_CACHE_SHARED",
    "KYTY_SHADER_CACHE_STAMP",
    "KYTY_SHADER_LOG_DIRECTION",
    "KYTY_SHADER_LOG_FOLDER",
    "KYTY_SHADER_VALIDATION",
    "KYTY_SHADER_VARIANT_LOG",
    "KYTY_SHARE_EMPTY_BUFFERS",
    "KYTY_SKIP_SHADERS",
    "KYTY_SPIRV_DEBUG_PRINTF",
    "KYTY_STARTUP_CHECKPOINT_SCOPE",
    "KYTY_STARTUP_REQUIRE_READY",
    "KYTY_STARTUP_WAIT_SECONDS",
    "KYTY_STRETCH",
    "KYTY_STRICT_PIPELINE_MANIFEST",
    "KYTY_SUBMIT_STATS",
    "KYTY_SUSPEND_POINT_DEPTH",
    "KYTY_SYNC_COMPILE_BUDGET_MS",
    "KYTY_SYNC_FRAME_BUDGET_MS",
    "KYTY_SYNC_SPARSE_BINDS",
    "KYTY_TABLE_DESCRIPTOR_WRITES",
    "KYTY_TABLE_MEMO_VERIFY",
    "KYTY_TABLE_RESOLUTIONS",
    "KYTY_TABLE_RUNTIME_EXACT_CAPACITY",
    "KYTY_TABLE_XPR",
    "KYTY_TEMPLATE_STORE_PATH",
    "KYTY_TESSELLATION",
    "KYTY_TESS_INDIRECT_VALIDATION",
    "KYTY_TESS_MAX_PATCHES",
    "KYTY_TEXTURE_BASE_TRIM",
    "KYTY_TILE_VIA_VRAM",
    "KYTY_TRACKER_TRACE",
    "KYTY_TRACKER_TRACE_LIMIT_MB",
    "KYTY_TRINITY",
    "KYTY_URGENT_WRITEBACK_WAIT",
    "KYTY_VBLANK_FREQUENCY",
    "KYTY_VISIBILITY_REPLACE",
    "KYTY_VISIBILITY_SHADOW",
    "KYTY_VULKAN_PRECOOK_COMPAT",
    "KYTY_VULKAN_VALIDATION",
    "KYTY_WAVE32_STAGE_SCOPE",
    "KYTY_WAVE_SPLIT_CHECK",
    "KYTY_WRITE_BACK_IMAGES",
};

static_assert(std::ranges::is_sorted(Names));
static_assert(std::ranges::adjacent_find(Names) == std::end(Names));

std::string MatchName(std::string_view name) {
    std::string result(name);
#ifdef _WIN32
    for (auto& letter : result) {
        if (letter >= 'a' && letter <= 'z') letter = static_cast<char>(letter - 'a' + 'A');
    }
#endif
    return result;
}

}

bool Read(std::string_view name) {
    const auto match = MatchName(name);
    return std::ranges::binary_search(Names, std::string_view(match));
}

std::vector<std::string> UnreadLines(const std::vector<std::string>& environment) {
    std::vector<std::pair<std::string, std::string>> unread;
    for (const auto& entry : environment) {
        const std::string_view name = std::string_view(entry).substr(0, entry.find('='));
        auto match = MatchName(name);
        if (match.starts_with(Prefix) &&
            !std::ranges::binary_search(Names, std::string_view(match))) {
            unread.emplace_back(std::move(match), name);
        }
    }
    std::ranges::sort(unread);
    unread.erase(std::ranges::unique(unread, [](const auto& left, const auto& right) {
        return left.first == right.first;
    }).begin(), unread.end());
    std::vector<std::string> lines;
    lines.reserve(unread.size());
    for (const auto& [match, name] : unread) {
        lines.push_back("[kyty] " + name + " is set but not read by this build\n");
    }
    return lines;
}

std::vector<std::string> EnvironmentEntries() {
    std::vector<std::string> entries;
#ifdef _WIN32
    char* block = GetEnvironmentStringsA();
    if (block == nullptr) return entries;
    for (const char* entry = block; *entry != '\0'; entry += entries.back().size() + 1) entries.emplace_back(entry);
    FreeEnvironmentStringsA(block);
#else
    for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) entries.emplace_back(*entry);
#endif
    return entries;
}

void ReportUnread(std::FILE* out) {
    static std::atomic<bool> reported{false};
    if (reported.exchange(true)) return;
    for (const auto& line : UnreadLines(EnvironmentEntries())) std::fputs(line.c_str(), out);
    std::fflush(out);
}

}
