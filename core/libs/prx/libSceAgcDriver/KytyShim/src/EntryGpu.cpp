#include "prx/libSceAgcDriver/KytyShim/src/EntryApi.hpp"
#include "prx/libSceAgcDriver/KytyShim/src/EntryPure.hpp"
#include "prx/libSceAgcDriver/KytyShim/src/Replay.hpp"
#include "prx/libSceAgcDriver/KytyShim/src/Settings.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#if !defined(ANYPS5_KYTY_DLL)
#include "prx/libSceAgcDriver/Execution/include/FrameRecorder.hpp"
#endif
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/HostThread.hpp"
#include "prx/libc/include/RunReport.hpp"
#include "common/frameProfile.h"
#include "prx/libc/include/Shutdown.hpp"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#if defined(__linux__)
extern "C" void KernelEnableHostTermination_nid_no_patch();
#endif
#include "prx/libkernel/Time/include/SleepWake.hpp"

#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/computeDispatchOrigin.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/renderer/pipeline/graphicsDefects.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/native_backend/renderGraph.h"
#include "graphics/native_backend/renderGraphPasses.h"
#include "graphics/host_gpu/trackerTrace.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window.h"
#include "kernel/memory.h"
#include "libs/agc.h"
#include "prx/libSceAgcDriver/Execution/include/HostReportSources.hpp"
#include "prx/libSceAgcDriver/Execution/include/HostReportVulkan.hpp"

#include <algorithm>
#include <cstring>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#ifdef _WIN32
namespace {
constexpr int PROT_READ = 1;
constexpr int PROT_WRITE = 2;
}
#endif

#if defined(ANYPS5_KYTY_DLL)
namespace KytyShim {
bool DllHostReportSetting();
void DllReportHost(const void* properties, const void* driver, const void* memory, std::uint32_t subgroupSize, const char* shaderStorePath);
}
#endif

namespace KytyShim {

void StartRuntime(bool persistentPipelineCache = true);
void ReportNativeRayTracing(const Libs::Graphics::GraphicContext& graphics);
void RouteInterrupts(Libs::Graphics::RenderContext& renderer);
void InstallFaultChain();
void RemoveFaultChain();

}

namespace KytyShim::Present {

void SubmitCpuFlip(Libs::Graphics::GuestGpu& gpu, const AgcDriver::FlipInfo& info);

}

namespace KytyShim::Entry {

namespace {

Libs::Graphics::RenderContext* g_renderer = nullptr;

bool HostWriteWatched(std::uintptr_t address, std::size_t bytes) {
    return Libs::LibKernel::Memory::GuestRangeWatched(address, bytes);
}

void NoteRunReportGpu(const Libs::Graphics::GraphicContext& graphics) {
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceProperties2(graphics.physical_device, &properties);
    std::string driverText = std::string(driver.driverName) + " " + driver.driverInfo;
    if (driver.driverName[0] == '\0' && driver.driverInfo[0] == '\0') driverText = std::to_string(properties.properties.driverVersion);
    LibcRunReportSetGpu_nid_no_patch(properties.properties.vendorID, properties.properties.deviceName, driverText.c_str(), properties.properties.apiVersion);
}

void ReportKytyHost(const Libs::Graphics::GraphicContext& graphics) {
    static std::atomic<bool> printed{false};
    if (printed.exchange(true)) return;
#if defined(ANYPS5_KYTY_DLL)
    VkPhysicalDeviceDriverProperties driverProperties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 deviceProperties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driverProperties};
    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceProperties2(graphics.physical_device, &deviceProperties);
    driverProperties.pNext = nullptr;
    const auto store = Libs::Graphics::ShaderStorePath().u8string();
    const std::string storeText(reinterpret_cast<const char*>(store.data()), store.size());
    DllReportHost(&deviceProperties.properties, &driverProperties, &graphics.physical_device_memory_properties, graphics.subgroup_size, storeText.c_str());
#else
    auto facts = AgcDriver::CollectHostFacts(AgcDriver::SystemHostSources([] {
        AgcDriver::HostShaderCacheFacts cache;
        const auto path = Libs::Graphics::ShaderStorePath();
        if (path.empty()) return cache;
        cache.enabled = true;
        cache.present = std::filesystem::is_regular_file(path);
        if (cache.present) cache.sizeMiB = std::filesystem::file_size(path) / (1024 * 1024);
        return cache;
    }));
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceProperties2(graphics.physical_device, &properties);
    facts.gpu = AgcDriver::CollectHostGpuIdentity(properties.properties, &driver, graphics.physical_device_memory_properties, graphics.subgroup_size);
    const auto text = AgcDriver::FormatHostReport(facts) + '\n';
    std::fputs(text.c_str(), stderr);
    std::fflush(stderr);
#endif
}

}

}

namespace Libs::Graphics {

using KytyShim::Entry::g_renderer;

void Initialize() {
    if (g_renderer != nullptr) throw std::runtime_error("kyty GPU backend: Libs::Graphics::Initialize called twice");
#if defined(ANYPS5_KYTY_DLL)
    const bool hostReport = KytyShim::DllHostReportSetting();
#else
    const char* hostReportSetting = std::getenv("ANYPS5_HOST_REPORT");
    const bool hostReport = hostReportSetting == nullptr || AgcDriver::ParseHostReportSetting(hostReportSetting);
#endif
    KytyShim::InstallFaultChain();
    GuestArena::GuestArenaSetHostWriteFilter_nid_no_patch(&KytyShim::Entry::HostWriteWatched);
    const auto width = Config::GetScreenWidth();
    const auto height = Config::GetScreenHeight();
    auto& presenter = WindowInit(width, height);
    if (LibcRunReportEnabled_nid_no_patch()) {
        presenter.Renderer().GetGraphics().report_compute_compile_defect = LibcRunReportComputeCompileDefect_nid_no_patch;
        Libs::Graphics::GraphicsDefects::SetReport(LibcRunReportGraphicsCompileDefect_nid_no_patch);
    }
    KytyShim::ReportNativeRayTracing(presenter.Renderer().GetGraphics());
    KytyShim::Entry::NoteRunReportGpu(presenter.Renderer().GetGraphics());
    if (hostReport) KytyShim::Entry::ReportKytyHost(presenter.Renderer().GetGraphics());
    KytyShim::Settings::ReportUnread(stderr);
    auto& video_out = VideoOut::VideoOutInit(width, height, presenter);
    g_renderer = &presenter.Renderer();
#if !defined(ANYPS5_KYTY_DLL)
    {
        const auto& graphics = g_renderer->GetGraphics();
        const auto  vulkan   = GetVulkanDeviceIdentity(graphics);
        const auto& props    = graphics.GetPhysicalDeviceProperties();
        const auto& props12  = graphics.GetVulkan12Properties();
        AgcDriver::FrameCaptureHook::DeviceIdentity identity;
        identity.available      = true;
        identity.vendorId       = vulkan.vendor_id;
        identity.deviceId       = vulkan.device_id;
        identity.driverVersion  = vulkan.driver_version;
        identity.driverId       = static_cast<std::uint32_t>(graphics.driver_id);
        identity.apiVersion     = props.apiVersion;
        identity.queueFamily    = vulkan.queue_family;
        identity.deviceType     = static_cast<std::uint32_t>(props.deviceType);
        identity.subgroupSize   = graphics.subgroup_size;
        identity.pipelineCacheUuid = vulkan.cache_uuid;
        std::strncpy(identity.name.data(), props.deviceName, identity.name.size() - 1);
        std::strncpy(identity.driverName.data(), props12.driverName, identity.driverName.size() - 1);
        std::strncpy(identity.driverInfo.data(), props12.driverInfo, identity.driverInfo.size() - 1);
        identity.capabilities = 0;
        const auto features = graphics.physical_device.getFeatures();
        if (graphics.sparse_buffers_enabled)
            identity.capabilities |= static_cast<std::uint64_t>(AgcDriver::FrameCaptureHook::DeviceCapability::SparseBinding);
        if (features.sparseResidencyBuffer)
            identity.capabilities |= static_cast<std::uint64_t>(AgcDriver::FrameCaptureHook::DeviceCapability::SparseResidencyBuffer);
        if (features.sparseResidencyImage2D || features.sparseResidencyImage3D)
            identity.capabilities |= static_cast<std::uint64_t>(AgcDriver::FrameCaptureHook::DeviceCapability::SparseResidencyImage);
        if (graphics.compute_subgroup_size_control_enabled)
            identity.capabilities |= static_cast<std::uint64_t>(AgcDriver::FrameCaptureHook::DeviceCapability::SubgroupSizeControl);
        if (graphics.ray_query_enabled)
            identity.capabilities |= static_cast<std::uint64_t>(AgcDriver::FrameCaptureHook::DeviceCapability::RayQuery);
        if (graphics.mesh_shader_enabled)
            identity.capabilities |= static_cast<std::uint64_t>(AgcDriver::FrameCaptureHook::DeviceCapability::MeshShader);
        if (graphics.external_memory_host_enabled)
            identity.capabilities |= static_cast<std::uint64_t>(AgcDriver::FrameCaptureHook::DeviceCapability::ExternalMemoryHost);
        AgcDriver::FrameCaptureHook::PublishDeviceIdentity(identity);
    }
#endif
    g_renderer->InitializeGpu(&video_out);
    KytyShim::RouteInterrupts(*g_renderer);
    AgcDriver::StartFrameCaptureGpu();
}

void Shutdown() {
    if (g_renderer == nullptr) throw std::runtime_error("kyty GPU backend: Libs::Graphics::Shutdown without Initialize");
    AgcDriver::StopFrameCaptureGpu();
    g_renderer->ShutdownGpu();
    VideoOut::VideoOutShutdown();
    WindowShutdown();
    KytyShim::RemoveFaultChain();
    GuestArena::GuestArenaSetHostWriteFilter_nid_no_patch(nullptr);
    g_renderer = nullptr;
}

}

namespace KytyShim::Entry {

namespace {

constexpr std::uint32_t ComputeQueueBase = 0x20;
constexpr std::uint32_t ComputeQueueCount = 7 * 8;
constexpr std::uint64_t DriverMemoryAddress = 0xfe0000000ull + GuestArena::GuestAddressOffset;
constexpr std::size_t DriverMemoryBytes = 2u << 20u;
constexpr std::uint64_t FsTableAddress = DriverMemoryAddress + 0x40000ull;
constexpr std::uint64_t FsTableSlots = 6u;
constexpr std::uint64_t FsTableSlotBytes = 16u;
constexpr std::uint64_t FsRoutineRecords = 8u;
constexpr std::uint64_t FsRoutineRecordBytes = 16u;
constexpr std::uint64_t FsRoutineTableAddress = FsTableAddress + FsTableSlots * FsTableSlotBytes;
constexpr std::uint64_t FsRoutineAddress = FsRoutineTableAddress + FsRoutineRecords * FsRoutineRecordBytes;
constexpr std::uint32_t ScalarSetpcB64LinkS14 = 0xbe80200eu;
constexpr std::uint32_t ScalarEndProgram = 0xbf810000u;
constexpr std::uint64_t FsTableDword3 = 0x5204u;
constexpr std::uint64_t SerialLabelAddress = DriverMemoryAddress + 0x80000ull;
constexpr std::size_t FlipSlotCount = 1024;
constexpr auto StopGateTimeout = std::chrono::seconds(2);

void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

struct FlipSlots {
    alignas(64) std::array<std::array<std::uint32_t, AgcDriver::FlipPacketWords>, FlipSlotCount> words{};
    std::array<std::atomic<bool>, FlipSlotCount> busy{};
    std::atomic<std::size_t> next{0};
    std::mutex mutex;
    std::condition_variable freed;
};

struct PendingEopFlip {
    std::uint32_t token = 0;
    AgcDriver::FlipInfo info{};
};

struct State {
    std::mutex startMutex;
    std::exception_ptr startFailure;
    std::mutex prestartMutex;
    std::thread prestart;
    std::exception_ptr prestartFailure;
    std::atomic<Libs::Graphics::RenderContext*> renderer{nullptr};
    std::atomic<bool> stopped{false};
    std::shared_timed_mutex gate;
    std::mutex outputsMutex;
    std::map<std::uint32_t, std::shared_ptr<AgcDriver::IVideoOutput>> outputs;
    std::mutex eopMutex;
    std::uint32_t nextEopToken = AgcDriver::EopFlipTokenBase;
    std::vector<PendingEopFlip> eopFlips;
    FlipSlots flipSlots;
    std::mutex vulkanLoader;
};

State& state() {
    static auto* instance = new State();
    return *instance;
}

void CheckStopping() {
    if (state().stopped.load(std::memory_order_acquire) || LibcShutdownToken_nid_postfix().stop_requested()) throw ProcessShutdown{};
}

void MapDriverMemory() {
    void* mapped = DirectMemoryMapHostView_nid_no_patch(DriverMemoryAddress, DriverMemoryBytes, PROT_READ | PROT_WRITE);
    if (reinterpret_cast<std::uint64_t>(mapped) != DriverMemoryAddress) throw std::runtime_error("the AGC driver memory was not mapped at its fixed address");
    auto* routineTable = reinterpret_cast<std::uint64_t*>(FsRoutineTableAddress);
    for (std::uint64_t record = 0; record < FsRoutineRecords; ++record) {
        routineTable[record * 2u] = FsRoutineAddress;
        routineTable[record * 2u + 1u] = 0u;
    }
    auto* routine = reinterpret_cast<std::uint32_t*>(FsRoutineAddress);
    routine[0] = ScalarSetpcB64LinkS14;
    routine[1] = ScalarEndProgram;
    auto* slot = reinterpret_cast<std::uint64_t*>(FsTableAddress);
    slot[0] = (FsRoutineTableAddress & 0xffffffffffffull) | 16ull << 48u;
    slot[1] = FsTableDword3 << 32u | FsRoutineRecords;
    GuestAllocations::Mutation mutation;
    mutation.Add(mapped, DriverMemoryBytes, true, true, true);
}

void EnsureDriverMemory() {
    static std::once_flag once;
    std::call_once(once, MapDriverMemory);
}

void CancelCompileWaits() {
    if (auto* renderer = state().renderer.load(std::memory_order_acquire)) {
        renderer->GetPipelineCache().CancelCompileWaitsForShutdown();
        return;
    }
    Common::FrameProfile::SetFailureSink(nullptr);
    Common::FrameProfile::Stop();
}

bool StopGpu() {
    auto& s = state();
    CancelCompileWaits();
    JoinPrestart(false);
    std::unique_lock gate(s.gate, std::defer_lock);
    const bool exclusive = gate.try_lock_for(StopGateTimeout);
    s.stopped.store(true, std::memory_order_release);
    std::lock_guard start(s.startMutex);
    auto* renderer = s.renderer.load(std::memory_order_acquire);
    if (renderer == nullptr) return true;
    renderer->GetGraphics().StopMemoryMinutes();
    if (!exclusive) {
        std::fprintf(stderr, "[kyty] GPU shutdown: a submission was still inside the GPU 2 s into the shutdown; leaving the Kyty GPU running until the process exits\n");
        std::fflush(stderr);
        return false;
    }
    std::exception_ptr failure;
    auto thread = Libc::StartHostThread([&failure, renderer] {
        try {
            if (renderer->ShutdownGpu(true)) renderer->ReleaseDeviceMemory();
        } catch (...) {
            failure = std::current_exception();
        }
    });
    thread.join();
    if (failure) std::rethrow_exception(failure);
    return true;
}

void ReportPrestartFailure() {
    auto& s = state();
    std::lock_guard lock(s.prestartMutex);
    if (s.prestart.joinable() || !s.prestartFailure) return;
    try {
        std::rethrow_exception(s.prestartFailure);
    } catch (const ProcessShutdown&) {
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[kyty] GPU start failed: %s\n", error.what());
        std::fflush(stderr);
    } catch (...) {
        std::fprintf(stderr, "[kyty] GPU start failed\n");
        std::fflush(stderr);
    }
}

void StopGpuAtExit() {
    bool stopped = false;
    try {
        stopped = StopGpu();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[kyty] GPU shutdown failed: %s\n", error.what());
        std::fflush(stderr);
    } catch (...) {
        std::fputs("[kyty] GPU shutdown failed\n", stderr);
        std::fflush(stderr);
    }
    ReportPrestartFailure();
    if (!stopped) Libs::Graphics::TrackerTrace::MarkIncomplete();
    Libs::Graphics::TrackerTrace::Finalize();
}

void RegisterStopAtExit() {
    static std::once_flag registered;
    std::call_once(registered, [] {
        LibcRegisterShutdown_nid_postfix(&StopGpuAtExit);
#if defined(__linux__)
        try {
            KernelEnableHostTermination_nid_no_patch();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[kyty] SIGTERM stays with its previous handler: %s\n", error.what());
            std::fflush(stderr);
        }
#endif
    });
}

#if defined(ANYPS5_KYTY_TRACKER_TRACE) && !defined(ANYPS5_KYTY_DLL)
const bool g_tracker_trace_shutdown_registered = [] {
    LibcRegisterShutdown_nid_postfix(&Libs::Graphics::TrackerTrace::Finalize);
    return true;
}();
#elif !defined(ANYPS5_KYTY_TRACKER_TRACE)
const bool g_tracker_trace_unavailable_reported = [] {
    if (const char* value = std::getenv("KYTY_TRACKER_TRACE"); value != nullptr && value[0] != '\0') {
        std::fputs("[kyty-tracker-trace] KYTY_TRACKER_TRACE requires an instrumented build\n", stderr);
        std::fflush(stderr);
    }
    return true;
}();
#endif

std::uint32_t* AcquireFlipSlot() {
    auto& slots = state().flipSlots;
    for (;;) {
        const auto start = slots.next.fetch_add(1, std::memory_order_relaxed);
        for (std::size_t probe = 0; probe < FlipSlotCount; ++probe) {
            const auto index = (start + probe) % FlipSlotCount;
            bool expected = false;
            if (slots.busy[index].compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return slots.words[index].data();
        }
        CheckStopping();
        std::unique_lock lock(slots.mutex);
        slots.freed.wait_for(lock, std::chrono::milliseconds(100));
    }
}

void SubmitWords(Libs::Graphics::GuestGpu& gpu, std::span<const std::uint32_t> commands, std::uint32_t queue) {
    if (commands.empty()) return;
    if (queue == 0) gpu.Submit(commands);
    else gpu.SubmitCompute(queue, commands);
}

void SubmitFlipPacket(Libs::Graphics::GuestGpu& gpu, const AgcDriver::FlipInfo& info) {
    auto* words = AcquireFlipSlot();
    const auto packet = EncodeFlipPacket(info);
    std::copy(packet.begin(), packet.end(), words);
    gpu.Submit(std::span<const std::uint32_t>(words, packet.size()));
}

void RequireOutput(std::uint32_t handle, const char* reason) {
    auto& s = state();
    std::lock_guard lock(s.outputsMutex);
    require(s.outputs.contains(handle), reason);
}

bool Submit(std::span<const std::uint32_t> commands, std::uint32_t queue) {
    auto& s = state();
    std::shared_lock gate(s.gate);
    CheckStopping();
    std::vector<EopFlipPoint> points;
    std::vector<AgcDriver::FlipInfo> flips;
    {
        std::lock_guard lock(s.eopMutex);
        if (!s.eopFlips.empty()) {
            std::vector<std::uint32_t> tokens;
            tokens.reserve(s.eopFlips.size());
            for (const auto& flip : s.eopFlips) tokens.push_back(flip.token);
            points = FindEopFlipPoints(commands, tokens);
            require(queue == 0 || points.empty(), "EOP flips on async queues are not implemented");
            if (points.empty()) {
                if (const auto inner = FindIndirectEopToken(commands, tokens)) {
                    char text[200];
                    std::snprintf(text, sizeof(text), "kyty GPU backend: the end-of-pipe release of EOP flip token 0x%08x is inside an indirect buffer; only releases in the submitted command buffer itself are supported", *inner);
                    throw std::runtime_error(text);
                }
            }
            for (const auto& point : points) {
                const auto found = std::find_if(s.eopFlips.begin(), s.eopFlips.end(), [&](const PendingEopFlip& flip) { return flip.token == point.token; });
                flips.push_back(found->info);
                s.eopFlips.erase(found);
            }
        }
    }
    auto& gpu = Gpu();
    std::size_t begin = 0;
    for (std::size_t i = 0; i < points.size(); ++i) {
        SubmitWords(gpu, commands.subspan(begin, points[i].end - begin), queue);
        SubmitFlipPacket(gpu, flips[i]);
        begin = points[i].end;
    }
    SubmitWords(gpu, commands.subspan(begin), queue);
    const bool boundary = queue == 0 && (!points.empty() || HasFlipPacket(commands));
    if (boundary) gpu.NoteFrameSubmitted();
    KytyShim::Replay::NoteSubmission(gpu, queue);
    return boundary;
}

}

Libs::Graphics::RenderContext& Renderer() {
    auto& s = state();
    if (auto* renderer = s.renderer.load(std::memory_order_acquire)) return *renderer;
    std::lock_guard lock(s.startMutex);
    if (auto* renderer = s.renderer.load(std::memory_order_acquire)) return *renderer;
    if (s.startFailure) std::rethrow_exception(s.startFailure);
    CheckStopping();
    EnsureDriverMemory();
    RegisterStopAtExit();
    std::exception_ptr failure;
    Libs::Graphics::RenderContext* started = nullptr;
    auto thread = Libc::StartHostThread([&failure, &started] {
        try {
            KytyShim::StartRuntime(!KytyShim::Replay::Tracking() || std::getenv("APS5_HEADLESS_PIPELINE_CACHE") != nullptr);
            Common::InitializeThreads();
            Libs::Graphics::Initialize();
            started = g_renderer;
        } catch (...) {
            failure = std::current_exception();
        }
    });
    thread.join();
    if (failure) {
        s.startFailure = failure;
        std::rethrow_exception(failure);
    }
    Common::FrameProfile::SetFailureSink(LibcRunReportRenderFailure_nid_no_patch);
    s.renderer.store(started, std::memory_order_release);
    started->GetPipelineCache().CancelCompileWaitsOn(LibcShutdownToken_nid_postfix());
    return *started;
}

Libs::Graphics::GuestGpu& Gpu() {
    return Renderer().GetGpu();
}

bool GpuStarted() {
    return state().renderer.load(std::memory_order_acquire) != nullptr;
}

namespace {

bool PrestartEnabled() {
    const char* value = std::getenv("ANYPS5_KYTY_PRESTART");
    if (value == nullptr || *value == '\0') return true;
    const std::string_view text(value);
    if (text != "0" && text != "1") throw std::runtime_error(std::string("KytyShim: ANYPS5_KYTY_PRESTART=") + value + " is neither 0 nor 1");
    return text == "1";
}

}

void PrestartGpu() {
    if (!PrestartEnabled()) return;
    auto& s = state();
    std::lock_guard lock(s.prestartMutex);
    if (s.prestart.joinable() || s.prestartFailure || GpuStarted()) return;
    CheckStopping();
    RegisterStopAtExit();
    s.prestart = Libc::StartHostThread([&s] {
        try {
            Renderer();
        } catch (...) {
            s.prestartFailure = std::current_exception();
        }
    });
}

void JoinPrestart(bool rethrow) {
    auto& s = state();
    std::lock_guard lock(s.prestartMutex);
    if (s.prestart.joinable()) {
        if (s.prestart.get_id() == std::this_thread::get_id()) throw std::runtime_error("kyty GPU backend: the GPU start thread cannot wait for itself");
        s.prestart.join();
    }
    if (rethrow && s.prestartFailure) std::rethrow_exception(s.prestartFailure);
}

std::shared_ptr<AgcDriver::IVideoOutput> VideoOutput(std::uint32_t handle) {
    auto& s = state();
    std::lock_guard lock(s.outputsMutex);
    const auto found = s.outputs.find(handle);
    return found == s.outputs.end() ? nullptr : found->second;
}

bool OwnsFlipPacket(const std::uint32_t* packet) {
    const auto& words = state().flipSlots.words;
    const auto* first = words.front().data();
    const auto* end = words.back().data() + AgcDriver::FlipPacketWords;
    return packet >= first && packet < end && (packet - first) % AgcDriver::FlipPacketWords == 0;
}

std::uint64_t* SerialLabels() {
    EnsureDriverMemory();
    return reinterpret_cast<std::uint64_t*>(SerialLabelAddress);
}

void ReleaseFlipPacket(const std::uint32_t* packet) {
    auto& slots = state().flipSlots;
    const auto index = static_cast<std::size_t>(packet - slots.words.front().data()) / AgcDriver::FlipPacketWords;
    slots.busy[index].store(false, std::memory_order_release);
    std::lock_guard lock(slots.mutex);
    slots.freed.notify_one();
}

}

namespace KytyShim::Entry {

void CheckGuestRange(const void* pointer, std::size_t bytes, std::size_t alignment) {
    const auto address = reinterpret_cast<std::uintptr_t>(pointer);
    if (address != 0 && alignment != 0 && address % alignment == 0 && bytes != 0 && Libs::LibKernel::Memory::IsFullyMapped(address, bytes)) return;
    CheckMappedRange(pointer, bytes, alignment);
}

namespace {

// ---------------------------------------------------------------------------
// T0 AGC tap (experimental RAGE-native backend, Phase 1 discovery).
// Records one JSONL line per submission at SubmitDescriptor, after
// CheckGuestRange and before the FrameRecorder branch, mirroring the
// recorder precedent exactly: observe, then accept/submit unchanged.
// Enabled only when KYTY_AGC_TAP=<path> is set; KYTY_AGC_TAP_WORDS=1 adds
// the full dword stream (hex) for the offline inventory walker
// (tools/native-backend/agc_pass_inventory.py). When disabled this is a single
// cached getenv check. The tap sees the pre-EOP-split guest stream; use
// submitScan counts as the primary comparator (AGC_TAP_DESIGN.md §4).
struct AgcTap {
    std::FILE* file = nullptr;
    bool       words = false;
    std::once_flag init_once;
    std::mutex mutex;
    std::atomic<std::uint64_t> serial {0};
    std::atomic<std::uint64_t> next_group {1};
    std::atomic<std::uint64_t> stub_hits {0};
    std::atomic<std::uint64_t> dropped {0};

    void Init() {
        std::call_once(init_once, [this] {
        const char* path = std::getenv("KYTY_AGC_TAP");
        if (path == nullptr || *path == '\0') return;
        file = std::fopen(path, "a");
        if (const char* w = std::getenv("KYTY_AGC_TAP_WORDS"); w != nullptr && std::string_view(w) == "1") words = true;
        });
    }
};

struct AgcTapGroupTls {
    std::uint64_t id = 0, prev_id = 0;
    std::uint32_t index = 0, count = 0, prev_index = 0, prev_count = 0;
};
thread_local AgcTapGroupTls g_tap_group;

AgcTap& Tap() {
    static AgcTap tap;
    return tap;
}

} // namespace

// Guest-PC origin ring, mirroring ComputeDispatchTrace: guest-side builders
// (our HLE libSceAgc runs as guest code, so its return address is a guest VA)
// record the origin of a command-buffer span; T0 captures it only on an exact
// address+count+head-words match. Mismatch => origin dropped (0), never guessed.
struct SubmitOrigin {
    std::uint64_t packet = 0;
    std::uint64_t caller_return = 0;
    std::array<std::uint32_t, 8> head {};
    std::uint32_t head_count = 0;
    std::uint32_t count = 0;
};
inline constexpr std::size_t SubmitOriginSlots = 65536;
inline std::array<SubmitOrigin, SubmitOriginSlots> submit_origins;
inline std::mutex submit_origin_mutex;

inline std::size_t SubmitOriginSlot(std::uint64_t packet) {
    return static_cast<std::size_t>(((packet >> 2) * 0x9e3779b97f4a7c15ull) >> 48) & (SubmitOriginSlots - 1);
}

void RecordSubmitOrigin(const std::uint32_t* packet, std::uint32_t count, std::uint64_t caller_return) {
    if (packet == nullptr || count == 0) return;
    const auto address = reinterpret_cast<std::uint64_t>(packet);
    std::lock_guard lock(submit_origin_mutex);
    auto& origin = submit_origins[SubmitOriginSlot(address)];
    origin.packet = address;
    origin.caller_return = caller_return;
    origin.count = count;
    origin.head_count = (std::min)(count, std::uint32_t{8});
    origin.head.fill(0);
    std::copy_n(packet, origin.head_count, origin.head.begin());
}

std::uint64_t CaptureSubmitOrigin(const Packet& descriptor) {
    if (descriptor.addr == nullptr || descriptor.dw_num == 0) return 0;
    const auto address = reinterpret_cast<std::uint64_t>(descriptor.addr);
    std::lock_guard lock(submit_origin_mutex);
    const auto& origin = submit_origins[SubmitOriginSlot(address)];
    if (origin.packet != address || origin.count != descriptor.dw_num) return 0;
    for (std::uint32_t i = 0; i < origin.head_count; ++i) {
        if (origin.head[i] != descriptor.addr[i]) return 0;
    }
    return origin.caller_return;
}

// Draw-origin ring (H-C3 contract, DRAW_ORIGINS.md §3): guest DcbDraw
// builders record (packet,count 3..16,guest caller) via TraceDraw; capture
// at CP draw resolution requires exact address+count+words match else 0.
struct DrawOrigin {
    std::uint64_t packet = 0;
    std::uint64_t caller_return = 0;
    std::array<std::uint32_t, 16> words {};
    std::uint32_t count = 0;
};
inline constexpr std::size_t DrawOriginSlots = 65536;
inline std::array<DrawOrigin, DrawOriginSlots> draw_origins;
inline std::mutex draw_origin_mutex;

inline std::size_t DrawOriginSlot(std::uint64_t packet) {
    return static_cast<std::size_t>(((packet >> 2) * 0x9e3779b97f4a7c15ull) >> 48) & (DrawOriginSlots - 1);
}

void RecordDrawOrigin(const std::uint32_t* packet, std::uint32_t count, std::uint64_t caller_return) {
    if (packet == nullptr || count < 3 || count > 16) return;
    const auto address = reinterpret_cast<std::uint64_t>(packet);
    std::lock_guard lock(draw_origin_mutex);
    auto& origin = draw_origins[DrawOriginSlot(address)];
    origin.packet = address;
    origin.caller_return = caller_return;
    origin.count = count;
    origin.words.fill(0);
    std::copy_n(packet, count, origin.words.begin());
}

std::uint64_t CaptureDrawOrigin(std::span<const std::uint32_t> packet) {
    if (packet.empty() || packet.size() > 16) return 0;
    const auto address = reinterpret_cast<std::uint64_t>(packet.data());
    std::lock_guard lock(draw_origin_mutex);
    const auto& origin = draw_origins[DrawOriginSlot(address)];
    if (origin.packet != address || origin.count != packet.size()) return 0;
    for (std::uint32_t i = 0; i < origin.count; ++i) {
        if (origin.words[i] != packet[i]) return 0;
    }
    return origin.caller_return;
}

// ---------------------------------------------------------------------------
// L3 builder trace (per-dispatch guest-PC attribution; ENCLOSING_ROUTINES.md
// §4.3/§3.4). Mechanism, least invasive under this file's ownership:
//   (a) stub30/39/61 entry interception already exists as the guest builders'
//       TraceDispatch -> AgcDriverRecordComputePacketOrigin_nid_no_patch
//       (Cb/DcbFlow/Acb Dispatch.cpp, guest RA via __builtin_return_address).
//       No guest-PC breakpoint/hook API exists in core/kyty, and the CP decode
//       loop (mechanism (b) proper) is outside this file, so the per-packet
//       resolution runs here at the submit seam (SubmitDescriptor/TapSubmit),
//       the last point owned by this TU that still sees the exact guest
//       packet identity (same address+words the CP Capture() matches on).
//   (b) At each submit, walk the submitted stream (outer + INDIRECT_BUFFER
//       inners, submitScan-shaped guards: depth<=4, 4M-dword budget, mapped-
//       only dereference, cycle set, malformed stops the walk) tracking the
//       CS shader data_addr from SET_SH_REG COMPUTE_PGM_LO/HI. Every compute
//       dispatch encountered yields one record keyed by (submit_serial,
//       ordinal-in-submit); guest_pc is resolved from the builder ring below
//       on exact address+count+words match, else 0 (never guessed).
// Gate: KYTY_BUILDER_TRACE=1 (cached bool; off = one comparison at the record
// hook and at SubmitDescriptor, zero behavior change). NOTE the guest-side
// TraceDispatch call itself is gated by KYTY_COMPUTE_DISPATCH_ORIGINS=1 in
// DispatchTrace.hpp (libSceAgc, outside this TU), so a trace run must set
// both variables; with only KYTY_BUILDER_TRACE set, records carry guest_pc=0.
// Output: JSONL to KYTY_BUILDER_TRACE_FILE (default: builder-trace.jsonl
// alongside KYTY_GPU_BREADCRUMBS_FILE, else in the cwd). Records pass through
// a bounded in-memory ring flushed at submit completion; when the ring is
// full (or contended) the record is dropped and counted, never blocking the
// submit path. `tick` is the command scheduler's CurrentTick sampled at
// submit time (renderer not started yet => 0); see scripts/l3_trace_join.py
// for the tick-tolerant breadcrumb join.

inline bool BuilderTraceEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("KYTY_BUILDER_TRACE");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return enabled;
}

enum class BuilderDispatchKind : std::uint8_t { Direct, Indirect, IndirectThreads };

struct BuilderTraceRecord {
    std::uint64_t tick = 0;
    std::uint64_t submit_serial = 0;
    std::uint64_t data_addr = 0;
    std::uint64_t guest_pc = 0;
    std::uint32_t ordinal = 0;
    std::uint32_t queue = 0;  // TRACE-QUEUE (WP-RE3): submit queue id (0=gfx CP, 0x20..=compute pipes)
    BuilderDispatchKind kind = BuilderDispatchKind::Direct;
};

struct BuilderTraceState {
    std::FILE* file = nullptr;
    std::once_flag init_once;
    std::mutex mutex;  // ring + file
    inline static constexpr std::size_t RingSlots = 65536;
    std::array<BuilderTraceRecord, RingSlots> ring{};
    std::uint64_t ring_head = 0;  // accepted pushes (monotonic)
    std::uint64_t ring_tail = 0;  // flushed pops (monotonic)
    std::uint64_t reported_dropped = 0;
    std::atomic<std::uint64_t> serial {0};
    std::atomic<std::uint64_t> builder_hits {0};
    std::atomic<std::uint64_t> dropped {0};

    void Init() {
        std::call_once(init_once, [this] {
            std::string path;
            if (const char* value = std::getenv("KYTY_BUILDER_TRACE_FILE"); value != nullptr && *value != '\0') {
                path = value;
            } else if (const char* crumbs = std::getenv("KYTY_GPU_BREADCRUMBS_FILE"); crumbs != nullptr && *crumbs != '\0') {
                path = (std::filesystem::path(crumbs).parent_path() / "builder-trace.jsonl").string();
            } else {
                path = "builder-trace.jsonl";
            }
            file = std::fopen(path.c_str(), "a");
        });
    }

    // Non-blocking push: try_lock + drop-and-count when full/contended.
    void Push(const BuilderTraceRecord& record) {
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock.owns_lock() || ring_head - ring_tail >= RingSlots) {
            dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        ring[ring_head % RingSlots] = record;
        ++ring_head;
    }

    // Drain at submit completion. Caller holds no locks; blocks only on the
    // trace mutex itself, never on a full ring.
    void Flush() {
        Init();
        if (file == nullptr) return;
        std::lock_guard lock(mutex);
        const auto drops = dropped.load(std::memory_order_relaxed);
        if (drops > reported_dropped) {
            std::fprintf(file, "{\"type\":\"summary\",\"dropped\":%llu,\"builder_hits\":%llu}\n",
                         static_cast<unsigned long long>(drops),
                         static_cast<unsigned long long>(builder_hits.load(std::memory_order_relaxed)));
            reported_dropped = drops;
        }
        bool wrote = false;
        while (ring_tail < ring_head) {
            const auto& record = ring[ring_tail % RingSlots];
            const char* kind = record.kind == BuilderDispatchKind::Direct         ? "direct"
                               : record.kind == BuilderDispatchKind::Indirect     ? "indirect"
                                                                                  : "indirect_threads";
            std::fprintf(file,
                         "{\"tick\":%llu,\"submit_serial\":%llu,\"ordinal\":%u,\"kind\":\"%s\","
                         "\"data_addr\":%llu,\"guest_pc\":%llu,\"queue\":%u}\n",  // TRACE-QUEUE
                         static_cast<unsigned long long>(record.tick),
                         static_cast<unsigned long long>(record.submit_serial), record.ordinal, kind,
                         static_cast<unsigned long long>(record.data_addr),
                         static_cast<unsigned long long>(record.guest_pc), record.queue);  // TRACE-QUEUE
            ++ring_tail;
            wrote = true;
        }
        if (wrote) std::fflush(file);
    }
};

BuilderTraceState& BuilderTrace() {
    static BuilderTraceState trace;
    return trace;
}

// Builder-origin ring: guest RA per emitted compute packet, exact-match
// discipline mirroring ComputeDispatchTrace/RecordDrawOrigin above.
struct BuilderOrigin {
    std::uint64_t packet = 0;
    std::uint64_t caller_return = 0;
    std::array<std::uint32_t, 5> words {};
    std::uint32_t count = 0;
};
inline constexpr std::size_t BuilderOriginSlots = 65536;
inline std::array<BuilderOrigin, BuilderOriginSlots> builder_origins;
inline std::mutex builder_origin_mutex;

void RecordBuilderOrigin(const std::uint32_t* packet, std::uint32_t count, std::uint64_t caller_return) {
    if (!BuilderTraceEnabled() || packet == nullptr || count < 3 || count > 5) return;
    BuilderTrace().Init();
    const auto address = reinterpret_cast<std::uint64_t>(packet);
    std::lock_guard lock(builder_origin_mutex);
    auto& origin = builder_origins[static_cast<std::size_t>(((address >> 2) * 0x9e3779b97f4a7c15ull) >> 48) &
                                    (BuilderOriginSlots - 1)];
    origin.packet = address;
    origin.caller_return = caller_return;
    origin.count = count;
    origin.words.fill(0);
    std::copy_n(packet, count, origin.words.begin());
    BuilderTrace().builder_hits.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t CaptureBuilderOrigin(const std::uint32_t* packet, std::uint32_t count) {
    if (packet == nullptr || count < 3 || count > 5) return 0;
    const auto address = reinterpret_cast<std::uint64_t>(packet);
    std::lock_guard lock(builder_origin_mutex);
    const auto& origin = builder_origins[static_cast<std::size_t>(((address >> 2) * 0x9e3779b97f4a7c15ull) >> 48) &
                                    (BuilderOriginSlots - 1)];
    if (origin.packet != address || origin.count != count) return 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (origin.words[i] != packet[i]) return 0;
    }
    return origin.caller_return;
}

// ---------------------------------------------------------------------------
// L3 shadow tokens (ENC-IMPL Phase 1, ENCLOSING_ROUTINES_2.md section 10;
// TOKEN-DERIVE rework, section 12). Authority split after TOKEN-DERIVE:
//   mint   = record-all, filtered at record entry (TOKEN-FIX10: raw groups
//            1x1x1 only, KYTY_L3_TOKEN_MINT_FILTER default on / "0" restores
//            record-all; see L3TokenMintFilterEnabled): the stub30 builder
//            (libSceAgc Cb/src/Dispatch.cpp, sceAgcCbDispatch) offers one
//            token per dispatch when
//            KYTY_L3_BUILDER_SHADOW=1, RA stored AS-IS and data_addr == 0
//            always (TOKEN-FIX4: derivation moved to the stamp walk; the
//            builder-side prefix scan returned 0 for ~all dispatches whose
//            PGM state was set in earlier/indirect buffers, run 6795
//            minted=53/unresolved=11846). No expected-address (and no RA)
//            rejection at mint: the baked-in expected constant broke on any
//            layout/session variance (run-6768 default 0xa8f5600 vs recent
//            runs' 0xa957a00 cluster -> queue empty 7/7). Zero-data tokens
//            are admitted; the only mint drops left are bounded-ring
//            pressure (try_lock/full, counted as dropped).
//   stamp  = bind to submit: TraceBuilderDispatches stamps each queued token
//            with (submit_serial, ordinal) by exact packet address, recording
//            the trace-walk data_addr as-is (stamped_data_addr; the walk
//            tracks COMPUTE_PGM_LO/HI across the whole submit incl. indirect
//            inners -- see BuilderTraceWalk). Unresolved is repurposed:
//            counted at stamp time iff walk_data == 0 AND token.data == 0.
//            TOKEN-FIX7: the stamp RA conjunction (trace guest_pc == builder
//            RA, stale 0x9330eb6) is no longer a stamp gate -- recorded as
//            telemetry (ra_conjunction / ra_ok) for Phase-2 drain use only
//            (drain candidate capture stays RA-gated); the address is never
//            a stamp gate either.
//   CP     = verify (the real authority, renderCompute.cpp, read-only here):
//            effective_data == cs_regs.data_addr AND shader_hash == 817d AND
//            token_ra == cp_ra at the DispatchDirect 817d gate, where
//            effective_data = stamped_data_addr != 0 ? stamped_data_addr :
//            token.data_addr (TOKEN-FIX4; scan-match and CP classify agree).
//   drain  = telemetry / log-only would-suppress decision (section 11):
//            data check is effective(token) == candidate.data_addr (walk
//            value at dispatch; candidate capture is the walk data), never
//            == the expected constant; ack identity vs effective(token) and
//            kind >= 2 retained (ENC-FIX). suppressed stays 0.
// The expected address (env KYTY_L3_BUILDER_SHADOW_DATA_ADDR, default the
// run-6768 cluster) now ONLY steers the telemetry baseline: mismatches are
// counted (addr_vs_expected_mismatch; ra_vs_expected_mismatch likewise for
// the builder RA) but never reject, drop, or stamp-gate a token. Tokens
// enter a bounded FIFO ring (16384, TOKEN-FIX10; try_lock mint: guest builder threads
// never block, drops are counted); the CP-side consumer pops tokens in
// order and logs alignment against the live dispatch. No suppression
// happens anywhere in Phase 1.
inline constexpr std::uint64_t L3ShadowBuilderRa = 0x9330eb6ull;  // private const (sole shadow-token copy; Cb kL3ShadowBuilderRa deleted in DISPATCH-FIX — Cb mint is record-all since TOKEN-DERIVE and records RA as-is; CP-side match is authority; keep in sync with prefixScan.h kPrefixScanDominantBuilderRa)

inline bool L3ShadowEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("KYTY_L3_BUILDER_SHADOW");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return enabled;
}

// TOKEN-FIX10: mint filter (mint pressure: run 6799 minted=11286 offers for
// stamped=100, evicted_unstamped=7169, queue_depth saturated at RingSlots;
// tokens minted during the 18k-class mega builds were evicted before the
// submit walk could stamp them, so the ENC tokens for serial 5364 ordinals
// 5176..5226 were gone at CP classify time, scan_matched=0). Filter seam is
// HERE (L3ShadowRecordToken entry), not the Cb builder: the record entry
// already receives the raw thread groups verbatim and can count filtered
// offers (mint_filtered) without a new Cb->EntryGpu API; Cb keeps forwarding
// every dispatch (packet emission unchanged; see Dispatch.cpp TOKEN-FIX10
// note). Kind is structural at this seam: the only minter is sceAgcCbDispatch
// (DispatchDirect), and the stamp walk only stamps Direct dispatches
// (NoteDispatch kind==Direct gate), so kind==Direct needs no separate check
// here (L3ShadowRecordToken has no kind parameter).
// Filter predicate: raw groups == 1x1x1. That is exactly the ENC candidate
// shape in the raw domain: the 817d CP dispatch is workgroup-mode
// (breadcrumb evidence run 6799: all 51 817d entries dim=1x1x1 with the
// ThreadDimensions flag CLEAR, so CP raw_groups == converted == 1x1x1 and
// the builder packet words are 1,1,1). Consumer audit (TOKEN-FIX10): the
// only consumers that can ever match a token are the ENC-block scan-pop /
// peek-classify (hash==817d, dims predicate token.groups == CP raw_groups),
// the kind=1/kind=2 acks those writes produce, and the log-only submit
// drain (candidate capture is walk-side and does not need a minted token;
// would-suppress additionally requires the queued token + kind>=2 ack).
// No non-1x1x1 direct dispatch can satisfy any of those today.
// TOKEN-FIX10-REVIEW forward-scope: this predicate is evidence-bound to
// 817d's shape; revisit before any new ENC target or thread-mode shape
// relies on tokens for excision (env0 restores record-all).
// Env: KYTY_L3_TOKEN_MINT_FILTER, default on. Exact "1" (or unset) enables
// the filter; exact "0" restores record-all legacy; any other value also
// falls back to record-all (safe direction: never starves tokens on a typo).
inline bool L3TokenMintFilterEnabled() {  // TOKEN-FIX10
    static const bool enabled = [] {
        const char* value = std::getenv("KYTY_L3_TOKEN_MINT_FILTER");
        return value == nullptr || std::string_view(value) == "1";
    }();
    return enabled;
}

// L3 Phase-2 suppression prep (ENCLOSING_ROUTINES_2.md section 11). HARD
// GATE, default OFF on both axes: suppression *decisions* are only ever
// evaluated when KYTY_L3_BUILDER_SUPPRESS=1 AND KYTY_L3_BUILDER_SHADOW=1
// (exact "1" matches, cached once, same pattern as above). Even then this
// workstream ONLY logs would-suppress decisions at the submit drain: no
// span is copied, excised, or substituted anywhere (see the drain
// comment below), so there is no env combination that suppresses a packet.
inline bool L3SuppressRequested() {
    static const bool requested = [] {
        const char* value = std::getenv("KYTY_L3_BUILDER_SUPPRESS");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return requested;
}

inline bool L3SuppressEnabled() {
    return L3SuppressRequested() && L3ShadowEnabled();
}

// TELEMETRY BASELINE ONLY (TOKEN-DERIVE, section 12): the expected address
// is no longer compared as a gate anywhere (mint/stamp/drain). It exists so
// addr_vs_expected_mismatch can report how far live builder-derived
// addresses drift from the env override / run-6768 default cluster. The env
// var now steers only that baseline; setting it can never make tokens mint
// or not mint.
inline std::uint64_t L3ShadowExpectedDataAddr() {
    static const std::uint64_t expected = [] {
        const char* value = std::getenv("KYTY_L3_BUILDER_SHADOW_DATA_ADDR");
        if (value != nullptr && *value != '\0') {
            char* end = nullptr;
            const auto parsed = std::strtoull(value, &end, 0);
            if (end != value) return static_cast<std::uint64_t>(parsed);
        }
        return std::uint64_t{0xa8f5600ull};  // run-6768 817d cluster (private const)
    }();
    return expected;
}

struct L3ShadowToken {
    std::uint64_t packet_addr = 0;
    std::uint64_t caller_return = 0;  // builder RA recorded as-is at mint
    std::uint64_t data_addr = 0;      // TOKEN-FIX4: builder passes 0 always at
                                      // mint (derivation moved to stamp walk);
                                      // nonzero only from legacy minters
    std::uint64_t stamped_data_addr = 0;  // trace-walk data_addr at stamp time,
                                          // recorded as-is (TOKEN-DERIVE); the
                                          // drain compares mint vs walk values
    std::uint64_t builder_seq = 0;
    std::uint64_t submit_serial = 0;  // 0 until stamped at the submit seam
    std::uint32_t ordinal = 0;        // builder-trace ordinal-in-submit
    std::uint32_t stamped = 0;
    std::uint32_t ra_conjunction = 0;  // 1 iff the submit-seam trace record for
                                       // this packet carried guest_pc == L3ShadowBuilderRa
                                       // at stamp time (Phase-2 gate input, section 11)
    std::uint32_t groups[3] = {0, 0, 0};
};

// TOKEN-FIX4: effective data = stamped walk value when present, else the
// mint-time field. This is the single definition every comparison site must
// use (scan predicate, peek classify, kind=1/kind=2 ack identity, drain
// checks): stamped_data_addr != 0 ? stamped_data_addr : data_addr.
inline std::uint64_t L3ShadowEffectiveData(const L3ShadowToken& token) {
    return token.stamped_data_addr != 0 ? token.stamped_data_addr : token.data_addr;
}

// One token stamped during a single TraceBuilderDispatches walk, captured
// into a per-walk stack-local vector by BuilderTraceWalk (owned by the
// submitting thread's walk object and moved out by TraceBuilderDispatches --
// not thread_local storage) and handed to the submit drain
// (SubmitDescriptor) for the Phase-2 would-suppress decision. Carries
// only values proven at stamp time; the drain re-reads the queued token and
// the ack registry under the token mutex before deciding.
// Per-walk cap (MINOR-5; TOKEN-OBS: 64 -> 1024): candidates past this are
// dropped into suppress_candidates_overflow (counter retained) instead of
// growing the vector unboundedly. The old 64 meant target ordinals 12500+
// in a giant submit never became candidates. Cost bound: drain scans
// <=1024 candidates x ring 16384 worst case per submit, only when
// SUPPRESS+SHADOW envs are on (candidates are collected only when
// L3SuppressRequested()).
inline constexpr std::size_t kL3MaxSuppressCandidatesPerWalk = 1024;  // TOKEN-OBS
struct L3StampedCandidate {
    std::uint64_t packet_addr = 0;
    std::uint64_t submit_serial = 0;
    std::uint64_t data_addr = 0;  // trace-walk data_addr at the dispatch
    std::uint32_t ordinal = 0;
    bool ra_ok = false;  // trace guest_pc == L3ShadowBuilderRa at stamp time
    bool stamped_ok = false;  // L3ShadowStampToken found+stamped the queued token
};

// CP ack registry (Phase-2 prep): one entry per consumed token, keyed by
// (submit_serial, ordinal), retained after the FIFO token is popped/cleared
// so the submit drain can consult it. Bounded hash table (AckSlots slots,
// <=64 probes; a full probe window evicts the home slot, counted). Guarded by the
// L3ShadowState mutex (same leaf lock as the ring; helpers below assume it
// is held). kind: 1 = popped by the CP 817d gate (existing ConsumeNext call
// site in renderCompute.cpp, read-only for this workstream: proves the CP
// reached the 817d-hash gate and popped this token, NOT that the token-data/
// RA/dims classification matched and NOT that a native op was recorded --
// both happen after ConsumeNext returns, inside renderCompute.cpp);
// 2 = explicit AgcDriverL3BuilderShadowAck_nid_no_patch call (reserved for
// main to wire after match+native-recorded in renderCompute.cpp). The drain
// requires kind==2 AND ack.builder_seq/data_addr identity == the queued
// token's before would-suppress (log only); a kind==1 ack (CP popped the
// token, nothing more proven) gets its own ack_kind1_only bucket and never
// authorizes. Because excision is deferred (section 11) this distinction
// cannot affect execution.
struct L3AckEntry {
    std::uint64_t serial = 0;
    std::uint64_t builder_seq = 0;
    std::uint64_t data_addr = 0;
    std::uint32_t ordinal = 0;
    std::uint32_t present = 0;
    std::uint32_t kind = 0;
};

struct L3ShadowState {
    // TOKEN-FIX10: 4096 -> 16384. L3ShadowToken is 72 bytes (6x u64 + ordinal/
    // stamped/ra_conjunction + groups[3]: 48 + 24, no tail padding), so the
    // ring grows 294912 B -> 1179648 B (~1.13 MiB static storage, one
    // process-lifetime array, no heap growth). Justification: with the
    // 1x1x1 mint filter the admitted stream is a small subset of offers, so
    // a full-mint eviction scan (O(RingSlots) under the try_lock hold) stays
    // rare; the scan-pop / stamp scans are O(live span), bounded by
    // RingSlots worst-case per attempt but in practice by the filtered live
    // count. 16384 also covers a whole mega-build admitted burst (run 6799:
    // 11286 record-all offers total) so ENC tokens survive from mint to the
    // submit-walk stamp. Stale horizon (kL3StampedStaleSerialHorizon=1024
    // serials) is unchanged: it is a serial-age bound, not a slot bound.
    inline static constexpr std::size_t RingSlots = 16384;  // TOKEN-FIX10 (was 4096)
    std::array<L3ShadowToken, RingSlots> ring{};
    std::mutex mutex;  // mint (try_lock) / stamp / consume; never nested inside other EntryGpu locks
    std::uint64_t ring_head = 0;  // accepted mints (monotonic)
    std::uint64_t ring_tail = 0;  // consumed pops (monotonic)
    std::atomic<std::uint64_t> next_seq {0};
    std::atomic<std::uint64_t> minted {0};
    std::atomic<std::uint64_t> dropped {0};
    std::atomic<std::uint64_t> mint_filtered {0};  // TOKEN-FIX10: offers rejected by the 1x1x1 mint filter (never seq-assigned, never queued; surfaced appended in [l3-token-counters] / [l3-suppress] summary)
    // TOKEN-DERIVE telemetry (section 12): mismatch-vs-expected counters.
    // Never gates mint/stamp/drain; the old rejected_ra/rejected_addr names
    // are kept as log aliases only (see the counter emitters below).
    std::atomic<std::uint64_t> ra_vs_expected_mismatch {0};
    std::atomic<std::uint64_t> addr_vs_expected_mismatch {0};
    std::atomic<std::uint64_t> unresolved {0};
    std::atomic<std::uint64_t> stamped {0};
    std::atomic<std::uint64_t> consumed {0};
    std::atomic<std::uint64_t> stale_dropped {0};  // TOKEN-FIX-6792: head drops via DropHeadIfSeq (not consumed-as-matched)
    std::atomic<std::uint64_t> scan_matched {0};  // TOKEN-SCANPOP: scan-pop consumes (subset of consumed)
    std::atomic<std::uint64_t> evicted_unstamped {0};  // TOKEN-FIX8: mint-full evictions of oldest unstamped live tokens
    std::atomic<std::uint64_t> evicted_stamped_stale {0};  // TOKEN-FIX9: mint-full evictions of a STALE stamped ring head (serial age > kL3StampedStaleSerialHorizon; fresh stamped tokens never evicted)
    // Phase-2 prep (section 11). suppress_applied is NEVER incremented by
    // this workstream (excision deferred to main; the guest span is always
    // submitted untouched) and exists so summaries/logs state it explicitly.
    inline static constexpr std::size_t AckSlots = 8192;
    static_assert((AckSlots & (AckSlots - 1u)) == 0u, "AckSlots must be a power of two (mask indexing)");
    std::array<L3AckEntry, AckSlots> acks{};
    std::atomic<std::uint64_t> ack_evicted {0};
    std::atomic<std::uint64_t> token_counters_decimation {0};
    std::atomic<std::uint64_t> suppress_candidates_overflow {0};
    std::atomic<std::uint64_t> suppress_applied {0};
    std::atomic<std::uint64_t> suppress_would {0};
    std::atomic<std::uint64_t> suppress_fb_shadow_off {0};
    std::atomic<std::uint64_t> suppress_fb_trace_off {0};
    std::atomic<std::uint64_t> suppress_fb_unstamped {0};
    std::atomic<std::uint64_t> suppress_fb_data_addr {0};
    std::atomic<std::uint64_t> suppress_fb_ra {0};
    std::atomic<std::uint64_t> suppress_fb_no_ack {0};
    std::atomic<std::uint64_t> suppress_fb_token_gone {0};
    std::atomic<std::uint64_t> suppress_fb_ack_kind1_only {0};
    std::atomic<std::uint64_t> suppress_fb_ack_identity {0};
    std::atomic<std::uint64_t> suppress_fb_ack_present_token_gone {0};
    // TOKEN-FIX5: per-queue cross-submit walk seed (queue -> terminal walk
    // data_addr). Bounded fixed array under mutex (try_lock at access sites:
    // contended/absent seed reads as 0 = the safe no-match direction);
    // clear-all on overflow (legal queues are 0 + 0x20..0x57 = 57 < 64).
    inline static constexpr std::size_t WalkSeedSlots = 64;
    std::array<std::pair<std::uint32_t, std::uint64_t>, WalkSeedSlots> walk_seeds{};
    std::size_t walk_seed_count = 0;  // guarded by mutex
};

L3ShadowState& L3Shadow() {
    static L3ShadowState state;
    return state;
}

// Ack registry helpers; caller must hold state.mutex (leaf lock, no nesting).
inline std::size_t L3AckHomeSlot(std::uint64_t serial, std::uint32_t ordinal) {
    const std::uint64_t hash = (serial * 0x9e3779b97f4a7c15ull) ^ (static_cast<std::uint64_t>(ordinal) * 0xbf58476d1ce4e5b9ull);
    return static_cast<std::size_t>(hash >> 32u) & (L3ShadowState::AckSlots - 1u);
}

void L3ShadowAckInsertLocked(std::uint64_t serial, std::uint32_t ordinal, std::uint64_t builder_seq,
                             std::uint64_t data_addr, std::uint32_t kind) {
    auto& state = L3Shadow();
    const std::size_t home = L3AckHomeSlot(serial, ordinal);
    for (std::size_t probe = 0; probe < 64u; ++probe) {
        auto& entry = state.acks[(home + probe) & (L3ShadowState::AckSlots - 1u)];
        if (entry.present != 0 && entry.serial == serial && entry.ordinal == ordinal) {
            // Non-crashing MAJOR-2 rule: only a kind >= existing entry may
            // overwrite kind+identity (a late kind=1 must not clobber kind=2).
            if (kind >= entry.kind) {
                entry.kind = kind;
                entry.builder_seq = builder_seq;
                entry.data_addr = data_addr;
            }
            return;
        }
        if (entry.present == 0) {
            entry.serial = serial;
            entry.ordinal = ordinal;
            entry.builder_seq = builder_seq;
            entry.data_addr = data_addr;
            entry.present = 1;
            entry.kind = kind;
            return;
        }
    }
    auto& entry = state.acks[home];  // probe window full: evict home slot (MINOR-2: counted in ack_evicted; lookup misses degrade to fallback)
    state.ack_evicted.fetch_add(1, std::memory_order_relaxed);
    entry.serial = serial;
    entry.ordinal = ordinal;
    entry.builder_seq = builder_seq;
    entry.data_addr = data_addr;
    entry.present = 1;
    entry.kind = kind;
}

// MAJOR-2: lookup returns the full ack identity, not just kind, so the
// drain can require builder_seq/data_addr equality with the queued token.
struct L3AckLookupResult {
    bool present = false;
    std::uint32_t kind = 0;
    std::uint64_t builder_seq = 0;
    std::uint64_t data_addr = 0;
};

L3AckLookupResult L3ShadowAckLookupLocked(std::uint64_t serial, std::uint32_t ordinal) {
    const auto& state = L3Shadow();
    const std::size_t home = L3AckHomeSlot(serial, ordinal);
    for (std::size_t probe = 0; probe < 64u; ++probe) {
        const auto& entry = state.acks[(home + probe) & (L3ShadowState::AckSlots - 1u)];
        if (entry.present == 0) return {};
        if (entry.serial == serial && entry.ordinal == ordinal)
            return {true, entry.kind, entry.builder_seq, entry.data_addr};
    }
    return {};
}

// TOKEN-OBS: forward declaration of the [l3-token-counters] emitter defined
// below (shared with the decimated drain emission, format unchanged), so the
// first-mint call site in L3ShadowRecordToken can reuse the same path.
void L3ShadowLogTokenCounters();

// TOKEN-FIX9: stamped-head staleness horizon, in submit_serial units (the
// token records submit_serial at stamp time but no stamp tick, so serial
// age is the available clock; BuilderTrace().serial is that same counter).
// Justification from measured CP lag: run 6797 submit->classify lagged 524
// ticks (~59 serials at the early ~8.9 ticks/serial rate); run 6798's CP
// submit-scan lagged the builder by at most ~101 submits (dispatches for
// submission 4569 discovered while builder serials reached 4670). 1024 is
// ~10x that worst observed lag, yet << RingSlots (16384, TOKEN-FIX10) and << the 3829-
// submit walk-no-rows gap, so a stuck stamped head ages out in-run and
// mint progress resumes; an 8192 horizon would exceed the whole 6798 run
// (death at serial 4670, head stamped at 506-619) and never fire.
// TOKEN-FIX9-REVIEW caveat: CP classify lag in serial units has NO hard
// upper bound (builder can outrun CP >1024 submits; 6797 heads aged
// >=3852 serials legitimately while dead). False eviction is therefore
// possible in theory; impact today is telemetry/suppression-candidate
// loss only (drain log-only, guest span untouched). Revisit horizon
// basis (stamp-tick vs CP progress) before excision relies on tokens;
// monitor evicted_stamped_stale vs consumed/token_gone per run.
inline constexpr std::uint64_t kL3StampedStaleSerialHorizon = 1024;  // TOKEN-FIX9

// TOKEN-SCANPOP: tombstone advancement. A scan-consumed token below the
// head is tombstoned in place (slot cleared to L3ShadowToken{}, i.e.
// builder_seq == 0 is the dead marker; see L3ShadowConsumeMatchingToken);
// it keeps occupying its ring slot until ring_tail passes it. Every head
// path (peek/consume/drop/mint-capacity) calls this first, under the same
// leaf lock, so the head is always a live token (or the ring is empty)
// and capacity accounting (ring_head - ring_tail) never counts
// tombstones below ring_tail. Amortized: each tombstone is passed once.
// Invariant: slots in [ring_tail, ring_head) with builder_seq == 0 exist
// only as scan tombstones (head pops clear + advance tail immediately).
void L3ShadowAdvanceTailLocked(L3ShadowState& state) {  // TOKEN-SCANPOP (caller holds state.mutex)
    while (state.ring_tail < state.ring_head) {
        const auto& token = state.ring[state.ring_tail % L3ShadowState::RingSlots];
        if (token.builder_seq != 0) break;
        ++state.ring_tail;
    }
}

// TOKEN-DERIVE mint = record-all (section 12): every stub30 dispatch
// the builder forwards (Cb/src/Dispatch.cpp gates on shadow only --
// TOKEN-GROUP record-all, no 1x1x1 conjunct: builder threadGroup* params
// are the real thread counts, e.g. 559x1x1, recorded verbatim as groups)
// is recorded with its RA AS-IS. Neither the expected address nor the
// builder RA rejects here any more -- both are counted as telemetry
// mismatches only (addr_vs_expected_mismatch / ra_vs_expected_mismatch).
// The CP-side match (effective_data == cs data_addr, token_ra == cp_ra,
// hash == 817d) remains the sole authority; mint sits under a bounded
// 16384 ring (TOKEN-FIX10) with try_lock so record-all can never block a guest builder
// thread or grow memory (overflow = dropped, counted).
// TOKEN-FIX4: zero-data tokens are admitted (the builder now passes
// data_addr == 0 always; derivation lives in the stamp walk). Admission
// is limited by capacity only (try_lock/full => dropped). `unresolved`
// is repurposed to stamp time (see L3ShadowStampToken), not mint.
void L3ShadowRecordToken(const std::uint32_t* packet, std::uint64_t caller_return, std::uint64_t data_addr,
                         std::uint32_t thread_group_x, std::uint32_t thread_group_y, std::uint32_t thread_group_z) {
    if (!L3ShadowEnabled() || packet == nullptr) return;
    auto& state = L3Shadow();
    // TOKEN-FIX10: 1x1x1 mint filter at record entry (see
    // L3TokenMintFilterEnabled). Filtered offers consume no builder_seq and
    // never reach the ring/stamp/consume paths; counted in mint_filtered.
    // Placed before the mismatch telemetry below, so with the filter on
    // ra_vs_expected_mismatch/addr_vs_expected_mismatch describe admitted
    // tokens only (minted + mint_filtered + dropped = total offers). The mint-full
    // eviction / stale-head logic below is unchanged and now rarely reached.
    if (L3TokenMintFilterEnabled() && !(thread_group_x == 1u && thread_group_y == 1u && thread_group_z == 1u)) {  // TOKEN-FIX10
        state.mint_filtered.fetch_add(1, std::memory_order_relaxed);  // TOKEN-FIX10
        return;  // TOKEN-FIX10
    }  // TOKEN-FIX10
    if (caller_return != L3ShadowBuilderRa) {
        state.ra_vs_expected_mismatch.fetch_add(1, std::memory_order_relaxed);
    }
    if (data_addr != 0 && data_addr != L3ShadowExpectedDataAddr()) {  // TOKEN-FIX4: 0 = not-yet-derived, not a mismatch
        state.addr_vs_expected_mismatch.fetch_add(1, std::memory_order_relaxed);
    }
    L3ShadowToken token;
    token.packet_addr = reinterpret_cast<std::uint64_t>(packet);
    token.caller_return = caller_return;
    token.data_addr = data_addr;
    token.builder_seq = state.next_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    token.groups[0] = thread_group_x;
    token.groups[1] = thread_group_y;
    token.groups[2] = thread_group_z;
    std::unique_lock lock(state.mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        state.dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    L3ShadowAdvanceTailLocked(state);  // TOKEN-SCANPOP: free tombstoned head slots before the capacity check (same lock)
    if (state.ring_head - state.ring_tail >= L3ShadowState::RingSlots) {
        // TOKEN-FIX8: mint-full unstamped eviction. Under this same
        // try_lock hold (bounded scan over the live span, span <=
        // RingSlots), tombstone the OLDEST live unstamped token
        // (builder_seq != 0 && stamped == 0; stamped tokens are skipped
        // by this scan -- TOKEN-FIX9 may still tombstone a stale stamped
        // HEAD below) exactly like scan-pop tombstones (slot
        // cleared to L3ShadowToken{}: builder_seq == 0 dead marker,
        // packet_addr cleared, so L3ShadowStampToken's seq==0 guard and
        // all later scans skip it). Then re-check capacity: only a
        // head-reachable eviction frees ring span immediately
        // (AdvanceTailLocked passes tombstones at the head); an interior
        // tombstone frees span when ring_tail later reaches it. Admit
        // only if the re-check passes -- when the ring is full,
        // ring_head % RingSlots == ring_tail % RingSlots, so appending
        // without room would overwrite the head token. If still full
        // (all live tokens stamped, or the eviction was interior),
        // TOKEN-FIX9 first tries the stale stamped head, then drops the
        // new token as before (dropped++).
        bool evicted = false;  // TOKEN-FIX8
        for (std::uint64_t index = state.ring_tail, scanned = 0;  // TOKEN-FIX8
             index < state.ring_head && scanned < L3ShadowState::RingSlots; ++index, ++scanned) {  // TOKEN-FIX8: scan bounded to ring size
            auto& queued = state.ring[index % L3ShadowState::RingSlots];  // TOKEN-FIX8
            if (queued.builder_seq != 0 && queued.stamped == 0) {  // TOKEN-FIX8: stamped tokens skipped by this scan (TOKEN-FIX9 head-only stale exception below)
                queued = L3ShadowToken{};  // TOKEN-FIX8: tombstone (builder_seq == 0 dead marker, as in scan-pop)
                evicted = true;  // TOKEN-FIX8
                break;  // TOKEN-FIX8: oldest unstamped only
            }
        }
        if (evicted) {  // TOKEN-FIX8
            state.evicted_unstamped.fetch_add(1, std::memory_order_relaxed);  // TOKEN-FIX8
            L3ShadowAdvanceTailLocked(state);  // TOKEN-FIX8: reclaim head slot(s) iff the tombstone run reaches the head
        }
        if (state.ring_head - state.ring_tail >= L3ShadowState::RingSlots) {  // TOKEN-FIX9: admission still impossible (eviction interior or none found)
            // TOKEN-FIX9: head-of-line progress. An unstamped eviction
            // behind a stamped head frees no span (6798: 114 stamped at
            // the head never drain because only the never-dispatched 817d
            // ENC block consumes them, evicted_unstamped saturated at
            // 4096-114 and every later mint dropped). If the live head is
            // stamped and stale (serial age beyond the horizon above --
            // the CP had ~10x its worst observed lag to reach it and did
            // not), tombstone the head only, freeing exactly one slot;
            // repeated mints walk successive stale heads one at a time.
            // Fresh stamped heads are never touched. O(1): after
            // AdvanceTailLocked the head slot is ring_tail itself.
            L3ShadowAdvanceTailLocked(state);  // TOKEN-FIX9: head is live (or ring empty, excluded by the full check)
            auto& head = state.ring[state.ring_tail % L3ShadowState::RingSlots];  // TOKEN-FIX9
            const std::uint64_t now_serial = BuilderTrace().serial.load(std::memory_order_relaxed);  // TOKEN-FIX9: latest allocated submit serial
            if (head.builder_seq != 0 && head.stamped != 0 && head.submit_serial != 0 &&  // TOKEN-FIX9
                now_serial > head.submit_serial &&  // TOKEN-FIX9: monotonic, guards unsigned wrap
                now_serial - head.submit_serial > kL3StampedStaleSerialHorizon) {  // TOKEN-FIX9: strictly beyond horizon
                head = L3ShadowToken{};  // TOKEN-FIX9: tombstone (builder_seq == 0 dead marker, as in scan-pop/unstamped eviction)
                state.evicted_stamped_stale.fetch_add(1, std::memory_order_relaxed);  // TOKEN-FIX9
                L3ShadowAdvanceTailLocked(state);  // TOKEN-FIX9: reclaim the freed head slot
            }
        }
        if (state.ring_head - state.ring_tail >= L3ShadowState::RingSlots) {  // TOKEN-FIX8: capacity re-check under the same hold
            state.dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    state.ring[state.ring_head % L3ShadowState::RingSlots] = token;
    ++state.ring_head;
    const bool first_mint = state.minted.fetch_add(1, std::memory_order_relaxed) == 0;  // TOKEN-OBS
    lock.unlock();  // TOKEN-OBS: release the leaf mutex before emitting; the emitter re-acquires it briefly for the queue_depth snapshot, so emitting here would self-deadlock. No other lock is held at this point (telemetry atomics above are lock-free).
    if (first_mint) L3ShadowLogTokenCounters();  // TOKEN-OBS: exactly once per process (only the fetch_add returning 0); unreachable when shadow is off (early return above)
}

// Stamp the oldest still-queued token for this exact packet address with the
// submit-seam (submit_serial, ordinal), recording the trace-walk data_addr
// as-is (TOKEN-DERIVE: no expected-address comparison or substitution at
// stamp). Called from the builder-trace walk after CaptureBuilderOrigin/
// Push have released their locks (no nesting).
bool L3ShadowStampToken(std::uint64_t packet_addr, std::uint64_t submit_serial, std::uint32_t ordinal, bool ra_conjunction,
                        std::uint64_t walk_data_addr) {
    if (!L3ShadowEnabled() || packet_addr == 0) return false;
    auto& state = L3Shadow();
    std::lock_guard lock(state.mutex);
    for (std::uint64_t index = state.ring_tail; index < state.ring_head; ++index) {
        auto& token = state.ring[index % L3ShadowState::RingSlots];
        if (token.builder_seq != 0 && token.packet_addr == packet_addr && token.stamped == 0) {  // TOKEN-SCANPOP: seq==0 tombstones are dead, never re-stamped
            token.submit_serial = submit_serial;
            token.ordinal = ordinal;
            token.stamped = 1;
            token.ra_conjunction = ra_conjunction ? 1u : 0u;
            token.stamped_data_addr = walk_data_addr;
            state.stamped.fetch_add(1, std::memory_order_relaxed);
            // TOKEN-FIX4: unresolved repurposed to stamp time -- a token
            // that reached stamp still without any data (walk found no
            // COMPUTE_PGM pair in this submit AND mint carried none).
            if (walk_data_addr == 0 && token.data_addr == 0) {
                state.unresolved.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        }
    }
    return false;
}

// ENC-M1: legacy/dangerous bare pop, kept only for compatibility. Pops the
// head token (ring_tail++) and inserts the kind=1 ack BEFORE the caller has
// classified the token, regardless of whether it matches the live dispatch.
// Any bypassed 817d dispatch therefore desynchronizes the ring and the next
// caller pops (and may falsely "match") a stale token. New callers must use
// L3ShadowPeekToken + L3ShadowConsumeIfSeqToken (peek-then-decide) below.
bool L3ShadowConsumeToken(std::uint64_t* builder_seq, std::uint64_t* submit_serial, std::uint32_t* ordinal,
                          std::uint64_t* data_addr, std::uint64_t* caller_return, std::uint32_t* stamped) {
    auto& state = L3Shadow();
    std::lock_guard lock(state.mutex);
    L3ShadowAdvanceTailLocked(state);  // TOKEN-SCANPOP: legacy bare pop must never return a tombstoned head slot
    if (state.ring_tail >= state.ring_head) return false;
    const auto& token = state.ring[state.ring_tail % L3ShadowState::RingSlots];
    if (builder_seq != nullptr) *builder_seq = token.builder_seq;
    if (submit_serial != nullptr) *submit_serial = token.submit_serial;
    if (ordinal != nullptr) *ordinal = token.ordinal;
    if (data_addr != nullptr) *data_addr = L3ShadowEffectiveData(token);  // TOKEN-FIX4: no stamped out-param here, return effective
    if (caller_return != nullptr) *caller_return = token.caller_return;
    if (stamped != nullptr) *stamped = token.stamped;
    // Phase-2 prep (section 11): CP ack, kind=1 (popped at the CP 817d gate;
    // see L3AckEntry for what this does and does not prove). Written here --
    // the only CP-consume entry point in this TU -- because the existing
    // renderCompute.cpp call site is read-only for this workstream and
    // returns no outcome to EntryGpu. Only stamped tokens can ack (an
    // unstamped pop has no (serial, ordinal) key); only when suppression was
    // requested+shadowed (otherwise Phase-1 behavior is byte-identical).
    if (token.stamped != 0 && L3SuppressEnabled())
        L3ShadowAckInsertLocked(token.submit_serial, token.ordinal, token.builder_seq, L3ShadowEffectiveData(token), 1u);  // TOKEN-FIX4
    state.ring[state.ring_tail % L3ShadowState::RingSlots] = L3ShadowToken{};
    ++state.ring_tail;
    state.consumed.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// ENC-M1: peek the head token WITHOUT popping it. Returns false iff the ring
// is empty (ring_tail >= ring_head); on true every non-null out-pointer is
// filled from the head token (packet_addr, caller_return, data_addr,
// builder_seq, submit_serial, ordinal, stamped, groups[0..2] via `groups`,
// an array of 3 uint32_t). No live token is mutated and no counter changes
// (ring_tail may advance past TOKEN-SCANPOP tombstone slots at the head):
// the caller classifies the snapshot against its live dispatch and, only
// on a match, pops via L3ShadowConsumeIfSeqToken with the peeked
// builder_seq.
// TOKEN-FIX4: trailing stamped_data_addr out-param (mirrors the scan API)
// so the CP classify can compute effective data for head tokens (data_addr
// stays the raw mint field, now usually 0).
bool L3ShadowPeekToken(std::uint64_t* packet_addr, std::uint64_t* caller_return, std::uint64_t* data_addr,
                       std::uint64_t* builder_seq, std::uint64_t* submit_serial, std::uint32_t* ordinal,
                       std::uint32_t* stamped, std::uint32_t* groups, std::uint64_t* stamped_data_addr) {
    auto& state = L3Shadow();
    std::lock_guard lock(state.mutex);
    L3ShadowAdvanceTailLocked(state);  // TOKEN-SCANPOP: head is the first live token, never a tombstone
    if (state.ring_tail >= state.ring_head) return false;
    const auto& token = state.ring[state.ring_tail % L3ShadowState::RingSlots];
    if (packet_addr != nullptr) *packet_addr = token.packet_addr;
    if (caller_return != nullptr) *caller_return = token.caller_return;
    if (data_addr != nullptr) *data_addr = token.data_addr;
    if (builder_seq != nullptr) *builder_seq = token.builder_seq;
    if (submit_serial != nullptr) *submit_serial = token.submit_serial;
    if (ordinal != nullptr) *ordinal = token.ordinal;
    if (stamped != nullptr) *stamped = token.stamped;
    if (groups != nullptr)
        for (std::size_t axis = 0; axis < 3u; ++axis) groups[axis] = token.groups[axis];
    if (stamped_data_addr != nullptr) *stamped_data_addr = token.stamped_data_addr;  // TOKEN-FIX4
    return true;
}

// ENC-M1: pop the head token ONLY if its builder_seq equals the expected seq
// (as previously returned by L3ShadowPeekToken). Returns false without
// popping when the ring is empty, expected_seq == 0, or the head seq differs
// (another consumer won the race between peek and consume, or the peeked head
// was already replaced). On a successful pop the kind=1 ack is written exactly
// as in L3ShadowConsumeToken (only for a stamped token while suppression is
// enabled), the slot is cleared, ring_tail advances, and consumed increments.
bool L3ShadowConsumeIfSeqToken(std::uint64_t expected_builder_seq) {
    if (expected_builder_seq == 0) return false;
    auto& state = L3Shadow();
    std::lock_guard lock(state.mutex);
    L3ShadowAdvanceTailLocked(state);  // TOKEN-SCANPOP: seq-guard applies to the first live head
    if (state.ring_tail >= state.ring_head) return false;
    const auto& token = state.ring[state.ring_tail % L3ShadowState::RingSlots];
    if (token.builder_seq != expected_builder_seq) return false;
    if (token.stamped != 0 && L3SuppressEnabled())
        L3ShadowAckInsertLocked(token.submit_serial, token.ordinal, token.builder_seq, L3ShadowEffectiveData(token), 1u);  // TOKEN-FIX4
    state.ring[state.ring_tail % L3ShadowState::RingSlots] = L3ShadowToken{};
    ++state.ring_tail;
    state.consumed.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// TOKEN-FIX-6792: pop the head token ONLY if its builder_seq equals the
// expected seq, WITHOUT writing any ack (kind stays 0/absent: a dropped
// token is NOT consumed-as-matched) and WITHOUT incrementing consumed.
// Increments stale_dropped instead. Mirrors L3ShadowConsumeIfSeqToken
// exactly except for the ack/consumed omission. Returns false without
// popping when the ring is empty, expected_seq == 0, or the head seq
// differs (raced). The caller (renderCompute ENC block) must only call
// this after K=16 consecutive stale classifications of this same seq;
// this function itself guarantees only seq equality under the lock at
// pop time.
bool L3ShadowDropHeadIfSeqToken(std::uint64_t expected_builder_seq) {
    if (expected_builder_seq == 0) return false;
    auto& state = L3Shadow();
    std::lock_guard lock(state.mutex);
    L3ShadowAdvanceTailLocked(state);  // TOKEN-SCANPOP: seq-guard applies to the first live head
    if (state.ring_tail >= state.ring_head) return false;
    const auto& token = state.ring[state.ring_tail % L3ShadowState::RingSlots];
    if (token.builder_seq != expected_builder_seq) return false;
    state.ring[state.ring_tail % L3ShadowState::RingSlots] = L3ShadowToken{};
    ++state.ring_tail;
    state.stale_dropped.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// TOKEN-SCANPOP: scan-pop consume. Under the leaf mutex, scans
// [ring_tail, ring_head) in ring (FIFO insertion) order for the FIRST
// (oldest queued) token that is stamped and matches ALL of
// (effective_data == query_data_addr, caller_return == query_caller_ra,
// groups == query groups). TOKEN-FIX4: effective_data prefers the stamped
// walk value (mint data is now 0); the data_addr out-param returns the
// EFFECTIVE value (== query on a hit) so ack.data == effective everywhere.
// This breaks head-of-line blocking: a matching
// token deep in the ring is consumed even when the head is an old
// unstamped/non-matching token, instead of waiting for K=16 stale-head
// drops to clear ~4k non-matching tokens one head at a time.
// Dims domain (TOKEN-GROUP-REVIEW BLOCKER-1): `groups` are the caller's
// RAW dispatch thread counts and token.groups are the builder's raw
// threadGroupX/Y/Z recorded verbatim at mint -- both the same domain.
// Callers must NOT pass converted workgroup_counts (see renderCompute.cpp
// ENC block: dispatch_threads_num / pre-conversion thread_group_*).
// On a hit: every non-null out-pointer is filled from the matched token
// (packet_addr, caller_return, data_addr, builder_seq, submit_serial,
// ordinal, stamped_data_addr) BEFORE tombstoning; the kind=1 ack is
// written exactly as in L3ShadowConsumeIfSeqToken (stamped tokens only,
// suppression enabled only -- the scan predicate already requires
// stamped, the condition is mirrored verbatim); the slot is tombstoned
// (cleared to L3ShadowToken{}: builder_seq == 0 dead marker, all identity
// fields zeroed, so stamp scan (packet_addr==0 / seq==0 guard),
// peek/consume/drop head paths (tail advancement), the drain candidate
// lookup ((serial,ordinal) + stamped==0 miss) and later scans
// (builder_seq==0 skip) all skip it); ring_tail is then advanced past
// any tombstoned head run. `consumed` increments exactly as on a head
// pop, plus `scan_matched`. Returns false (no token touched beyond
// opportunistic tail advancement) when nothing matches, or on a zero
// query data_addr / caller_ra / null groups (a zero RA can never be a
// legitimate equality match here; callers gate cp_ra != 0 likewise).
// Ordering / generation-crossing caveat (MAJOR-3, explicit): FIFO queue
// order makes the first match the oldest queued match, and if the head
// matches it IS the first match (scan and peek-then-consume agree). But
// a deeper match is consumed for the CURRENT live dispatch even though
// its own dispatch was bypassed/skipped the CP gate entirely (thin/meta/
// check-pass/pipeline-missing bypasses never reach the ENC block) -- the
// same caveat the stale-head mechanism carried, now explicit: scan-pop
// proves (stamped, data, RA, raw dims) equality for this dispatch, not
// that this live dispatch is the matched token's own dispatch.
// Cost: one bounded pass over at most RingSlots slots under the leaf
// lock per attempt (mint try_lock contenders may drop+count meanwhile).
bool L3ShadowConsumeMatchingToken(std::uint64_t query_data_addr, std::uint64_t query_caller_ra,
                                  const std::uint32_t* groups, std::uint64_t* packet_addr,
                                  std::uint64_t* caller_return, std::uint64_t* data_addr,
                                  std::uint64_t* builder_seq, std::uint64_t* submit_serial,
                                  std::uint32_t* ordinal, std::uint64_t* stamped_data_addr) {
    if (query_data_addr == 0 || query_caller_ra == 0 || groups == nullptr) return false;  // TOKEN-SCANPOP
    auto& state = L3Shadow();
    std::lock_guard lock(state.mutex);
    L3ShadowAdvanceTailLocked(state);  // TOKEN-SCANPOP
    for (std::uint64_t index = state.ring_tail; index < state.ring_head; ++index) {
        auto& token = state.ring[index % L3ShadowState::RingSlots];
        if (token.builder_seq == 0) continue;  // TOKEN-SCANPOP: tombstone, already consumed by an earlier scan
        if (token.stamped == 0) continue;
        const std::uint64_t effective_data = L3ShadowEffectiveData(token);  // TOKEN-FIX4
        if (effective_data != query_data_addr) continue;
        if (token.caller_return != query_caller_ra) continue;
        if (token.groups[0] != groups[0] || token.groups[1] != groups[1] || token.groups[2] != groups[2]) continue;
        if (packet_addr != nullptr) *packet_addr = token.packet_addr;
        if (caller_return != nullptr) *caller_return = token.caller_return;
        if (data_addr != nullptr) *data_addr = effective_data;  // TOKEN-FIX4: effective, not raw mint field
        if (builder_seq != nullptr) *builder_seq = token.builder_seq;
        if (submit_serial != nullptr) *submit_serial = token.submit_serial;
        if (ordinal != nullptr) *ordinal = token.ordinal;
        if (stamped_data_addr != nullptr) *stamped_data_addr = token.stamped_data_addr;
        if (token.stamped != 0 && L3SuppressEnabled())
            L3ShadowAckInsertLocked(token.submit_serial, token.ordinal, token.builder_seq, effective_data, 1u);  // TOKEN-FIX4
        token = L3ShadowToken{};  // TOKEN-SCANPOP: tombstone (builder_seq == 0 dead marker)
        L3ShadowAdvanceTailLocked(state);  // TOKEN-SCANPOP: reclaim head slot(s) immediately when the match was the head
        state.consumed.fetch_add(1, std::memory_order_relaxed);
        state.scan_matched.fetch_add(1, std::memory_order_relaxed);  // TOKEN-SCANPOP
        return true;
    }
    return false;
}

// NOTE (TOKEN-DERIVE): the third out-param kept its positional slot for the
// read-only CP-side caller (renderCompute.cpp prints it as "rejected_addr");
// its value is now addr_vs_expected_mismatch (telemetry, never a rejection
// count -- mint rejects on address no more). Main may relabel CP-side later.
// TOKEN-FIX-6792: positional signature deliberately unchanged -- all five
// out-params are occupied (no spare for stale_dropped); stale_dropped is
// exposed via the fprintf emitters below and the CP-side counter instead.
void L3ShadowCounters(std::uint64_t* minted, std::uint64_t* dropped, std::uint64_t* addr_vs_expected_mismatch,
                      std::uint64_t* unresolved, std::uint64_t* stamped) {
    auto& state = L3Shadow();
    if (minted != nullptr) *minted = state.minted.load(std::memory_order_relaxed);
    if (dropped != nullptr) *dropped = state.dropped.load(std::memory_order_relaxed);
    if (addr_vs_expected_mismatch != nullptr) *addr_vs_expected_mismatch = state.addr_vs_expected_mismatch.load(std::memory_order_relaxed);
    if (unresolved != nullptr) *unresolved = state.unresolved.load(std::memory_order_relaxed);
    if (stamped != nullptr) *stamped = state.stamped.load(std::memory_order_relaxed);
}

// Explicit CP ack (kind=2): reserved for main to call from renderCompute.cpp
// after BOTH the Phase-1 classification matched (stamped, effective_data ==
// cs_regs.data_addr, token_ra == CP RA, token raw groups == CP raw
// dispatch counts -- TOKEN-SCANPOP: raw domain both sides, never the
// converted workgroup_counts and never a hardcoded 1x1x1) AND a native op was recorded
// (TryPrefixScanAtDispatchSite / shadow-record outcome). No caller exists in
// this workstream (renderCompute.cpp is read-only here); the strong symbol
// below is the plumbing main wires when excision is implemented. No-op
// unless suppression+shadow are both on.
void L3ShadowAckToken(std::uint64_t submit_serial, std::uint32_t ordinal, std::uint64_t builder_seq, std::uint64_t data_addr) {
    if (!L3SuppressEnabled() || submit_serial == 0) return;
    auto& state = L3Shadow();
    std::lock_guard lock(state.mutex);
    L3ShadowAckInsertLocked(submit_serial, ordinal, builder_seq, data_addr, 2u);
}

// MINOR-1: shadow_off/ra/data_addr fallback buckets are redundant single-source checks today (same cached env / same stamp-time conjunction re-proven at drain); kept distinct only for observability.
enum class L3SuppressReason : std::uint32_t {
    kShadowOff = 0,
    kTraceOff,
    kUnstamped,
    kDataAddr,
    kRaMissing,
    kNoCpAck,
    kTokenGone,
    kAckKind1Only,
    kAckIdentityMismatch,
    kAckPresentTokenGone,
    kCount,
};

std::uint64_t L3SuppressNoteFallback(L3SuppressReason reason) {
    auto& state = L3Shadow();
    switch (reason) {
        case L3SuppressReason::kShadowOff: return state.suppress_fb_shadow_off.fetch_add(1, std::memory_order_relaxed) + 1;
        case L3SuppressReason::kTraceOff: return state.suppress_fb_trace_off.fetch_add(1, std::memory_order_relaxed) + 1;
        case L3SuppressReason::kUnstamped: return state.suppress_fb_unstamped.fetch_add(1, std::memory_order_relaxed) + 1;
        case L3SuppressReason::kDataAddr: return state.suppress_fb_data_addr.fetch_add(1, std::memory_order_relaxed) + 1;
        case L3SuppressReason::kRaMissing: return state.suppress_fb_ra.fetch_add(1, std::memory_order_relaxed) + 1;
        case L3SuppressReason::kNoCpAck: return state.suppress_fb_no_ack.fetch_add(1, std::memory_order_relaxed) + 1;
        case L3SuppressReason::kTokenGone: return state.suppress_fb_token_gone.fetch_add(1, std::memory_order_relaxed) + 1;
        case L3SuppressReason::kAckKind1Only: return state.suppress_fb_ack_kind1_only.fetch_add(1, std::memory_order_relaxed) + 1;
        case L3SuppressReason::kAckIdentityMismatch: return state.suppress_fb_ack_identity.fetch_add(1, std::memory_order_relaxed) + 1;
        case L3SuppressReason::kAckPresentTokenGone: return state.suppress_fb_ack_present_token_gone.fetch_add(1, std::memory_order_relaxed) + 1;
        case L3SuppressReason::kCount: break;
    }
    return 0;
}

const char* L3SuppressReasonName(L3SuppressReason reason) {
    switch (reason) {
        case L3SuppressReason::kShadowOff: return "shadow_off";
        case L3SuppressReason::kTraceOff: return "trace_off";
        case L3SuppressReason::kUnstamped: return "unstamped";
        case L3SuppressReason::kDataAddr: return "data_addr";
        case L3SuppressReason::kRaMissing: return "ra_conjunction_missing";
        case L3SuppressReason::kNoCpAck: return "no_cp_ack";
        case L3SuppressReason::kTokenGone: return "token_gone";
        case L3SuppressReason::kAckKind1Only: return "ack_kind1_only";
        case L3SuppressReason::kAckIdentityMismatch: return "ack_identity_mismatch";
        case L3SuppressReason::kAckPresentTokenGone: return "ack_present_token_gone";
        case L3SuppressReason::kCount: break;
    }
    return "unknown";
}

void L3SuppressLogSummary() {
    auto& state = L3Shadow();
    const std::uint64_t fallbacks = state.suppress_fb_shadow_off.load(std::memory_order_relaxed) +
                                    state.suppress_fb_trace_off.load(std::memory_order_relaxed) +
                                    state.suppress_fb_unstamped.load(std::memory_order_relaxed) +
                                    state.suppress_fb_data_addr.load(std::memory_order_relaxed) +
                                    state.suppress_fb_ra.load(std::memory_order_relaxed) +
                                    state.suppress_fb_no_ack.load(std::memory_order_relaxed) +
                                    state.suppress_fb_token_gone.load(std::memory_order_relaxed) +
                                    state.suppress_fb_ack_kind1_only.load(std::memory_order_relaxed) +
                                    state.suppress_fb_ack_identity.load(std::memory_order_relaxed) +
                                    state.suppress_fb_ack_present_token_gone.load(std::memory_order_relaxed);
    std::fprintf(stderr,
                 "[l3-suppress] summary would_suppress=%llu suppressed=%llu fallback=%llu "
                 "shadow_off=%llu trace_off=%llu unstamped=%llu data_addr=%llu ra_missing=%llu no_cp_ack=%llu token_gone=%llu "
                 "ack_kind1_only=%llu ack_identity_mismatch=%llu ack_present_token_gone=%llu ack_evicted=%llu "
                 "minted=%llu dropped=%llu addr_vs_expected_mismatch=%llu rejected_addr=%llu "
                 "ra_vs_expected_mismatch=%llu rejected_ra=%llu unresolved=%llu stamped=%llu consumed=%llu "
                 "stale_dropped=%llu scan_matched=%llu candidates_overflow=%llu evicted_unstamped=%llu evicted_stamped_stale=%llu mint_filtered=%llu excision=deferred\n",  // TOKEN-FIX-6792; TOKEN-FIX8: evicted_unstamped appended; TOKEN-FIX9: evicted_stamped_stale appended; TOKEN-FIX10: mint_filtered appended
                 static_cast<unsigned long long>(state.suppress_would.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_applied.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(fallbacks),
                 static_cast<unsigned long long>(state.suppress_fb_shadow_off.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_trace_off.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_unstamped.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_data_addr.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_ra.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_no_ack.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_token_gone.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_ack_kind1_only.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_ack_identity.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_ack_present_token_gone.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.ack_evicted.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.minted.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.dropped.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.addr_vs_expected_mismatch.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.addr_vs_expected_mismatch.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.ra_vs_expected_mismatch.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.ra_vs_expected_mismatch.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.unresolved.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.stamped.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.consumed.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.stale_dropped.load(std::memory_order_relaxed)),  // TOKEN-FIX-6792
                 static_cast<unsigned long long>(state.scan_matched.load(std::memory_order_relaxed)),  // TOKEN-SCANPOP
                 static_cast<unsigned long long>(state.suppress_candidates_overflow.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.evicted_unstamped.load(std::memory_order_relaxed)),  // TOKEN-FIX8
                 static_cast<unsigned long long>(state.evicted_stamped_stale.load(std::memory_order_relaxed)),  // TOKEN-FIX9
                 static_cast<unsigned long long>(state.mint_filtered.load(std::memory_order_relaxed)));  // TOKEN-FIX10
    std::fflush(stderr);
}

std::uint64_t L3SuppressDecisionTotal() {
    auto& state = L3Shadow();
    return state.suppress_would.load(std::memory_order_relaxed) +
           state.suppress_fb_shadow_off.load(std::memory_order_relaxed) +
           state.suppress_fb_trace_off.load(std::memory_order_relaxed) +
           state.suppress_fb_unstamped.load(std::memory_order_relaxed) +
           state.suppress_fb_data_addr.load(std::memory_order_relaxed) +
           state.suppress_fb_ra.load(std::memory_order_relaxed) +
           state.suppress_fb_no_ack.load(std::memory_order_relaxed) +
           state.suppress_fb_token_gone.load(std::memory_order_relaxed) +
           state.suppress_fb_ack_kind1_only.load(std::memory_order_relaxed) +
           state.suppress_fb_ack_identity.load(std::memory_order_relaxed) +
           state.suppress_fb_ack_present_token_gone.load(std::memory_order_relaxed);
}

// TOKEN COUNTER EMISSION (EVIDENCE-6791; TOKEN-OBS: also emitted once from
// L3ShadowRecordToken on the minted 0->1 transition, after that path's
// try_lock is released): [l3-token-counters] is emitted from
// L3SuppressDrainDecide (EntryGpu submit drain, every 256th drain call when
// KYTY_L3_BUILDER_SHADOW=1, allocation-free fprintf, leaf lock only for the
// queue-depth snapshot on that tick). Unlike the CP-side [l3-shadow-token]
// summary in renderCompute.cpp -- which prints only every 256
// matched/mismatched and only on a successful pop, so an all-empty-queue run
// never surfaces minted/dropped/addr_vs_expected_mismatch -- this site is
// reached on ordinary submits regardless of CP pops or suppress env. The
// full token counters are also folded into L3SuppressLogSummary above. The
// builder (guest) side stays silent; this summary is the mechanism.
// TOKEN-DERIVE (section 12): rejected_addr/rejected_ra keys are retained as
// aliases of addr_vs_expected_mismatch/ra_vs_expected_mismatch (same values,
// telemetry only -- nothing is rejected on address or RA at mint any more).
// suppressed=0 is printed literally and always: the drain is log-only.
void L3ShadowLogTokenCounters() {
    if (!L3ShadowEnabled()) return;
    auto& state = L3Shadow();
    std::uint64_t queue_depth = 0;
    {
        std::lock_guard lock(state.mutex);
        L3ShadowAdvanceTailLocked(state);  // SCANPOP-MINORS: depth excludes head tombstones; interior tombstones still counted until tail passes
        queue_depth = state.ring_head >= state.ring_tail ? state.ring_head - state.ring_tail : 0u;
    }
    std::fprintf(stderr,
                 "[l3-token-counters] minted=%llu dropped=%llu addr_vs_expected_mismatch=%llu rejected_addr=%llu "
                 "ra_vs_expected_mismatch=%llu rejected_ra=%llu unresolved=%llu "
                 "stamped=%llu consumed=%llu stale_dropped=%llu scan_matched=%llu queue_depth=%llu ack_evicted=%llu ack_kind1_only=%llu "  // TOKEN-FIX-6792
                 "ack_identity_mismatch=%llu ack_present_token_gone=%llu candidates_overflow=%llu "
                 "would_suppress=%llu evicted_unstamped=%llu evicted_stamped_stale=%llu mint_filtered=%llu suppressed=0\n",  // TOKEN-FIX8: evicted_unstamped appended; TOKEN-FIX9: evicted_stamped_stale appended; TOKEN-FIX10: mint_filtered appended
                 static_cast<unsigned long long>(state.minted.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.dropped.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.addr_vs_expected_mismatch.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.addr_vs_expected_mismatch.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.ra_vs_expected_mismatch.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.ra_vs_expected_mismatch.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.unresolved.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.stamped.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.consumed.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.stale_dropped.load(std::memory_order_relaxed)),  // TOKEN-FIX-6792
                 static_cast<unsigned long long>(state.scan_matched.load(std::memory_order_relaxed)),  // TOKEN-SCANPOP
                 static_cast<unsigned long long>(queue_depth),
                 static_cast<unsigned long long>(state.ack_evicted.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_ack_kind1_only.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_ack_identity.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_fb_ack_present_token_gone.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_candidates_overflow.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.suppress_would.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(state.evicted_unstamped.load(std::memory_order_relaxed)),  // TOKEN-FIX8
                 static_cast<unsigned long long>(state.evicted_stamped_stale.load(std::memory_order_relaxed)),  // TOKEN-FIX9
                 static_cast<unsigned long long>(state.mint_filtered.load(std::memory_order_relaxed)));  // TOKEN-FIX10
    std::fflush(stderr);
}

// Submit-drain would-suppress decision (Phase-2 prep, LOG ONLY). Called from
// SubmitDescriptor after TraceBuilderDispatches (which stamped the tokens
// and returned the per-walk candidates) and before the guest span is handed
// to Submit()/the FrameRecorder. It NEVER modifies, copies, or substitutes
// the span: the untouched guest span is always submitted, so
// suppress_applied stays 0 by construction in this workstream.
//
// Excision is deferred to main for cause (section 11): (i) causality -- a CP
// ack for a token of THIS submit normally cannot exist at drain time, because
// the CP consumes the token only after Submit() enqueues this very submit, so
// a same-submit ack-gated excision would need a deferred/blocked submit the
// scheduler does not offer at this seam. Caveat (not "cannot exist"): a
// concurrent duplicate/replayed submit of the same packet (another guest
// thread submitting the same buffer, or a resubmit) can race this drain --
// the CP may pop the token from the earlier submit between stamp and drain,
// making token_gone (or ack_present_token_gone, telemetry only) the
// observable outcome; that race does not prove an ack pre-existed for THIS
// submit. (ii) span lifetime --
// GuestGpu::Submit stores the span pointer in an async Submission, so a host
// copy would need lifetime ownership in the scheduler (not owned here);
// (iii) EOP-flip splitting in Submit() and the FrameRecorder descriptor path
// both operate on the original span/descriptor; (iv) stamped ordinals span
// INDIRECT_BUFFER inners, which are not part of the outer span at all.
// Decision per candidate requires ALL of (precedence order): suppress env
// on, shadow env on, token still queued and stamped (with packet_addr ==
// candidate.packet_addr), effective(token) == candidate.data_addr
// (candidate capture is the trace-walk value at dispatch; TOKEN-FIX4
// effective prefers stamped_data_addr from that same walk -- never == the
// expected constant), RA conjunction record present (trace guest_pc AND
// token.ra_conjunction AND token.caller_return), CP ack recorded for
// (serial, ordinal) with ack.kind == 2 AND ack.builder_seq/data_addr ==
// token.builder_seq/effective(token). Any failure => fallback, counted by reason,
// guest packet kept (always). Fresh tokens therefore normally log fallback
// reason=no_cp_ack: that is the causality proof, not a bug.
void L3SuppressDrainDecide(const std::vector<L3StampedCandidate>& candidates) {
    // Token-counter emission (EVIDENCE-6791): throttled [l3-token-counters]
    // every 256th drain call, reachable in shadow-only runs (before the
    // suppress-requested early return below) and on submits with no
    // candidates, unlike the CP-side summary which needs a successful pop.
    if (L3ShadowEnabled()) {
        const std::uint64_t n = L3Shadow().token_counters_decimation.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n % 256u == 0u) L3ShadowLogTokenCounters();
    }
    if (!L3SuppressRequested()) return;
    if (candidates.empty()) {
        // No stampable token this submit. Count only configuration doubt
        // (shadow/trace off, which make stamping impossible); a trace-on
        // submit with zero 817d candidates needs no decision and is not
        // counted (most submits).
        if (!L3ShadowEnabled()) {
            const std::uint64_t n = L3SuppressNoteFallback(L3SuppressReason::kShadowOff);
            if (n <= 16u || n % 64u == 0u) {
                std::fprintf(stderr, "[l3-suppress] fallback reason=shadow_off kept=guest n=%llu excision=deferred\n",
                             static_cast<unsigned long long>(n));
                std::fflush(stderr);
            }
        } else if (!BuilderTraceEnabled() || BuilderTrace().file == nullptr) {
            const std::uint64_t n = L3SuppressNoteFallback(L3SuppressReason::kTraceOff);
            if (n <= 16u || n % 64u == 0u) {
                std::fprintf(stderr, "[l3-suppress] fallback reason=trace_off kept=guest n=%llu excision=deferred\n",
                             static_cast<unsigned long long>(n));
                std::fflush(stderr);
            }
        }
        return;
    }
    auto& state = L3Shadow();
    for (const auto& candidate : candidates) {
        L3SuppressReason reason = L3SuppressReason::kCount;  // kCount == would-suppress
        std::uint32_t ack_kind = 0;
        std::uint64_t seq = 0;
        {
            std::lock_guard lock(state.mutex);
            const auto ack = L3ShadowAckLookupLocked(candidate.submit_serial, candidate.ordinal);
            ack_kind = ack.kind;
            const L3ShadowToken* found = nullptr;
            for (std::uint64_t index = state.ring_tail; index < state.ring_head; ++index) {
                const auto& token = state.ring[index % L3ShadowState::RingSlots];
                if (token.builder_seq != 0 && token.stamped != 0 && token.submit_serial == candidate.submit_serial && token.ordinal == candidate.ordinal) {  // TOKEN-SCANPOP: tombstones (fields cleared) miss
                    found = &token;
                    break;
                }
            }
            if (!L3SuppressEnabled()) {
                reason = L3SuppressReason::kShadowOff;
            } else if (found == nullptr) {
                // MAJOR-3 telemetry (never authorization): ack was looked up
                // above, before this branch, solely so ack-present-but-token-
                // popped is its own bucket instead of plain token_gone.
                // Never stamped (mint dropped/unresolved: stamp call failed)
                // vs stamped then popped/overwritten before the drain ran.
                if (candidate.stamped_ok && ack.present)
                    reason = L3SuppressReason::kAckPresentTokenGone;
                else
                    reason = candidate.stamped_ok ? L3SuppressReason::kTokenGone : L3SuppressReason::kUnstamped;
            } else if (found->packet_addr != candidate.packet_addr) {
                // MINOR-3: cheap identity guard; mismatch counts as token_gone.
                reason = L3SuppressReason::kTokenGone;
                seq = found->builder_seq;
            } else if (L3ShadowEffectiveData(*found) != candidate.data_addr) {  // TOKEN-FIX4
                // TOKEN-DERIVE self-consistency, TOKEN-FIX4 form: effective
                // (stamped walk value, else mint field) vs the candidate's
                // walk capture for the same stamped packet, not == expected.
                // found->stamped_data_addr was recorded from this same walk
                // value at stamp time, so a freshly stamped token passes by
                // construction; a mint-only (unstamped-value) token is still
                // cross-checked against the walk capture.
                reason = L3SuppressReason::kDataAddr;
                seq = found->builder_seq;
            } else if (!candidate.ra_ok || found->ra_conjunction == 0 || found->caller_return != L3ShadowBuilderRa) {
                reason = L3SuppressReason::kRaMissing;
                seq = found->builder_seq;
            } else if (!ack.present || ack.kind == 0) {
                reason = L3SuppressReason::kNoCpAck;
                seq = found->builder_seq;
            } else if (ack.builder_seq != found->builder_seq || ack.data_addr != L3ShadowEffectiveData(*found)) {  // TOKEN-FIX4
                // MAJOR-2: ack identity must equal the queued token's identity.
                reason = L3SuppressReason::kAckIdentityMismatch;
                seq = found->builder_seq;
            } else if (ack.kind < 2u) {
                // MAJOR-1: kind==1 (CP popped, nothing more proven) never
                // authorizes would-suppress; distinct counted bucket.
                reason = L3SuppressReason::kAckKind1Only;
                seq = found->builder_seq;
            } else {
                // MAJOR-3 reachability (would-suppress, LOG ONLY, suppressed=0):
                // requires ack.kind==2 wired up by main in renderCompute.cpp
                // after match+native-recorded (no caller exists today) AND
                // the token still queued at drain. Currently unreachable by
                // construction: kind=2 has no caller, and a kind=1 ack implies
                // the CP already popped this token (found==nullptr above).
                seq = found->builder_seq;
            }
        }
        if (reason == L3SuppressReason::kCount) {
            const std::uint64_t n = state.suppress_would.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 16u || n % 64u == 0u) {
                std::fprintf(stderr,
                             "[l3-suppress] would-suppress serial=%llu ordinal=%u seq=%llu ack_kind=%u suppressed=0 kept=guest excision=deferred n=%llu\n",
                             static_cast<unsigned long long>(candidate.submit_serial), candidate.ordinal,
                             static_cast<unsigned long long>(seq), ack_kind,
                             static_cast<unsigned long long>(n));
                std::fflush(stderr);
            }
        } else {
            const std::uint64_t n = L3SuppressNoteFallback(reason);
            if (n <= 16u || n % 64u == 0u) {
                std::fprintf(stderr,
                             "[l3-suppress] fallback reason=%s serial=%llu ordinal=%u seq=%llu ack_kind=%u suppressed=0 kept=guest excision=deferred n=%llu\n",
                             L3SuppressReasonName(reason),
                             static_cast<unsigned long long>(candidate.submit_serial), candidate.ordinal,
                             static_cast<unsigned long long>(seq), ack_kind,
                             static_cast<unsigned long long>(n));
                std::fflush(stderr);
            }
        }
        const std::uint64_t total = L3SuppressDecisionTotal();
        if (total != 0u && total % 256u == 0u) L3SuppressLogSummary();
    }
}

namespace {

// PM4 constants mirrored from graphics/guest_gpu/pm4.h (kept local so this
// TU does not grow a new include dependency for a logging-only walk).
constexpr std::uint32_t kPm4ClearState = 0x12;
constexpr std::uint32_t kPm4DispatchDirect = 0x15;
constexpr std::uint32_t kPm4DispatchIndirect = 0x16;
constexpr std::uint32_t kPm4IndirectBuffer = 0x3F;
constexpr std::uint32_t kPm4Rewind = 0x59;
constexpr std::uint32_t kPm4SetShRegIndirect = 0x63;
constexpr std::uint32_t kPm4SetShReg = 0x76;
constexpr std::uint32_t kPm4SetUconfigReg = 0x79;        // TOKEN-FIX6: pm4.h IT_SET_UCONFIG_REG
constexpr std::uint32_t kPm4SetUconfigRegIndex = 0x7A;   // TOKEN-FIX6: pm4.h IT_SET_UCONFIG_REG_INDEX
constexpr std::uint32_t kSqThreadTraceUserdata2 = 0x342;  // TOKEN-FIX6: pm4.h SQ_THREAD_TRACE_USERDATA_2
constexpr std::uint32_t kUserdataTagResetQueue = 0xCE000000u;  // TOKEN-FIX6: pm4.h USERDATA_TAG_RESET_QUEUE
constexpr std::uint32_t kResetQueueShState = 1u << 1u;  // TOKEN-FIX6: pm4.h ResetQueueOp::ShState
constexpr std::uint32_t kPm4Nop = 0x10;
constexpr std::uint32_t kPm4RContextState = 0x1A;  // pm4.h R_CONTEXT_STATE
constexpr std::uint32_t kPm4RDispatchReset = 0x09;  // TOKEN-FIX5: pm4.h R_DISPATCH_RESET
constexpr std::uint32_t kComputePgmLo = 0x20C;     // pm4.h COMPUTE_PGM_LO
constexpr std::uint32_t kComputePgmHi = 0x20D;     // pm4.h COMPUTE_PGM_HI
constexpr std::uint32_t kUseThreadDimensions = 1u << 5u;  // COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS
constexpr std::uint32_t kWalkMaxDepth = 4;
constexpr std::uint32_t kWalkBudgetDw = 1u << 22u;
constexpr std::uint32_t kWalkMaxRewindFollows = 4;  // TOKEN-FIX8: per-walk (per-submit) cap on REWIND crossings followed forward; excess stops the walk as before

std::uint32_t Pm4PacketSizeDw(std::uint32_t header) {
    if ((header & 0x3fffff00u) == 0x3fff1000u) return 1u;
    if ((header >> 30u) == 0u) return ((header >> 16u) & 0x3fffu) + 1u;
    return ((header >> 16u) & 0x3fffu) + 2u;
}

// TOKEN-FIX5: cross-submit seed accessors for the L3ShadowState walk_seeds
// map. try_lock only (the submit path must never block on the token mutex):
// a contended load reads 0 and a contended store is skipped, both of which
// bias a per-token stamp toward mismatch/no-match. TOKEN-FIX6 (correction):
// that is a bias, not a guarantee -- a stale seed value can still coincide
// with a later dispatch's CP data (same RA/groups) under scan-pop matching,
// so seed correctness must not be relied on for suppression decisions (the
// drain remains log-only; ack identity checks mitigate).
inline std::uint64_t L3WalkSeedLoad(std::uint32_t queue) {
    auto& shadow = L3Shadow();
    std::unique_lock lock(shadow.mutex, std::try_to_lock);
    if (!lock.owns_lock()) return 0;
    for (std::size_t i = 0; i < shadow.walk_seed_count; ++i) {
        if (shadow.walk_seeds[i].first == queue) return shadow.walk_seeds[i].second;
    }
    return 0;
}

inline void L3WalkSeedStore(std::uint32_t queue, std::uint64_t data_addr) {
    auto& shadow = L3Shadow();
    std::unique_lock lock(shadow.mutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    for (std::size_t i = 0; i < shadow.walk_seed_count; ++i) {
        if (shadow.walk_seeds[i].first == queue) {
            shadow.walk_seeds[i].second = data_addr;
            return;
        }
    }
    if (shadow.walk_seed_count >= L3ShadowState::WalkSeedSlots) {
        shadow.walk_seeds.fill({});
        shadow.walk_seed_count = 0;  // TOKEN-FIX5: simple clear-all on overflow
    }
    shadow.walk_seeds[shadow.walk_seed_count++] = {queue, data_addr};
}

inline void L3WalkSeedClear(std::uint32_t queue) {
    auto& shadow = L3Shadow();
    std::unique_lock lock(shadow.mutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    for (std::size_t i = 0; i < shadow.walk_seed_count; ++i) {
        if (shadow.walk_seeds[i].first == queue) shadow.walk_seeds[i].second = 0;
    }
}

struct BuilderTraceWalk {
    std::uint64_t tick = 0;
    std::uint64_t serial = 0;
    std::uint32_t ordinal = 0;
    std::uint32_t queue = 0;  // TOKEN-FIX5: per-queue seed identity
    std::uint64_t data_addr = 0;  // TOKEN-FIX5: seeded per-queue in TraceBuilderDispatches
    bool stopped = false;
    std::uint32_t budget = kWalkBudgetDw;
    std::unordered_set<std::uint64_t> visited;
    // TOKEN-FIX8: bounded REWIND-follow cycle guard (packet addresses of
    // followed REWINDs this walk; forward-only motion already terminates
    // in-span, this also stops aliased re-entry via INDIRECT_BUFFER).
    std::array<std::uint64_t, kWalkMaxRewindFollows> rewind_positions{};
    std::uint32_t rewinds_followed = 0;  // TOKEN-FIX8
    // Phase-2 prep: stampable 817d candidates from this walk, returned to
    // SubmitDescriptor for the log-only drain decision (empty unless
    // KYTY_L3_BUILDER_SUPPRESS=1; see L3SuppressDrainDecide).
    std::vector<L3StampedCandidate> suppress_candidates;

    // Resolve an INDIRECT_BUFFER body {addr_lo, addr_hi, control}; empty span
    // (and no state change) when unmapped/zero/over-budget/already visited.
    std::span<const std::uint32_t> ResolveIndirect(const std::uint32_t* body) {
        const std::uint64_t address = (body[0] & ~0x3ull) | (static_cast<std::uint64_t>(body[1]) << 32u);
        const std::uint32_t dwords = body[2] & 0xfffffu;
        if (address == 0 || dwords == 0 || dwords > budget) return {};
        const std::uint64_t key = ((address >> 2u) * 0x9e3779b97f4a7c15ull) ^ dwords;
        if (!visited.insert(key).second) return {};
        const std::uint64_t bytes = static_cast<std::uint64_t>(dwords) * sizeof(std::uint32_t);
        // SHIM-WALK: IsFullyMapped proves a guest mapping, not host readability (6803 ACCERR class)
        if (!Libs::LibKernel::Memory::IsFullyMapped(address, static_cast<std::size_t>(bytes)) ||
            Libs::LibKernel::Memory::MayFaultOnGpuRead(address, bytes)) return {};
        return {reinterpret_cast<const std::uint32_t*>(address), dwords};
    }

    void NoteDispatch(const std::uint32_t* packet, std::uint32_t count, BuilderDispatchKind kind) {
        BuilderTraceRecord record;
        record.tick = tick;
        record.submit_serial = serial;
        record.ordinal = ordinal++;
        record.kind = kind;
        record.data_addr = data_addr;
        record.queue = queue;  // TRACE-QUEUE (WP-RE3): walk queue threaded by TraceBuilderDispatches
        record.guest_pc = CaptureBuilderOrigin(packet, count);
        BuilderTrace().Push(record);
        // TOKEN-FIX4: walk_data_addr = the walk's COMPUTE_PGM_LO/HI state at
        // this dispatch (member data_addr, updated by the SET_SH_REG cases in
        // Walk below in encounter order and persisted across INDIRECT_BUFFER
        // recursion -- it lives on the walk object, not per-span). Stamped
        // into token.stamped_data_addr and captured into the drain candidate
        // below; mint-time data_addr is 0 now (builder derivation deleted),
        // so this walk value is the primary data source.
        const std::uint64_t walk_data_addr = data_addr;  // TOKEN-FIX4
        // L3 shadow token stamp (Phase 1; TOKEN-DERIVE section 12): bind the
        // queued builder token for this exact packet to (submit_serial,
        // ordinal) at the submit seam, recording the walk data_addr as-is.
        // Sequential after the origin/trace locks above (no lock nesting);
        // no-ops unless KYTY_L3_BUILDER_SHADOW=1. TOKEN-FIX7: the stamp RA
        // conjunct (trace guest_pc == L3ShadowBuilderRa) is REMOVED from the
        // stamping condition -- it is stale across builds (runs 6794-6796:
        // 817d dispatches carry RA 0x2f91f70, trace guest_pc == CP cp_ra,
        // vs the run-6768 attribution 0x9330eb6), so stamped was always 0.
        // TOKEN-FIX8: token match (mint RA == trace RA == cp_ra) is
        // parallel telemetry/kind-2 evidence only; it does NOT gate the
        // stamp or any replacement (proof chains are in renderCompute).
        // ra_ok (guest_pc == L3ShadowBuilderRa) is still recorded as
        // telemetry (ra_conjunction / candidate.ra_ok) but never gates the
        // stamp; drain candidates remain RA-gated by design (log-only
        // below). The expected address likewise never gates stamping
        // (telemetry only, counted at mint).
        if (L3ShadowEnabled() && kind == BuilderDispatchKind::Direct) {  // TOKEN-FIX7: stamp ungated by RA
            const bool ra_ok = record.guest_pc == L3ShadowBuilderRa;  // TOKEN-FIX7: telemetry only (stale const)
            const bool stamped_ok = L3ShadowStampToken(reinterpret_cast<std::uint64_t>(packet), record.submit_serial,
                                                       record.ordinal, ra_ok,
                                                       walk_data_addr);  // TOKEN-FIX4 (ra_ok arg TOKEN-FIX7)
            // Phase-2 prep: hand every stampable candidate (stamped or not --
            // the drain distinguishes via stamped_ok) to the submit drain.
            // Only collected when suppression was requested, so shadow-only
            // runs keep Phase-1 behavior exactly. TOKEN-FIX7: candidate
            // capture STAYS RA-gated (is ra_ok) -- the stamp ungates above,
            // but drain candidate selection is not widened (telemetry-only
            // drain, candidate semantics unchanged).
            if (L3SuppressRequested() && ra_ok) {  // TOKEN-FIX7: drain candidate stays RA-gated
                if (suppress_candidates.size() < kL3MaxSuppressCandidatesPerWalk) {
                    suppress_candidates.push_back(L3StampedCandidate{
                        reinterpret_cast<std::uint64_t>(packet), record.submit_serial, walk_data_addr,  // TOKEN-FIX4: walk data
                        record.ordinal, ra_ok, stamped_ok});  // TOKEN-FIX7: ra_ok telemetry (== guest_pc == L3ShadowBuilderRa)
                } else {
                    L3Shadow().suppress_candidates_overflow.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }

    void Walk(std::span<const std::uint32_t> commands, std::uint32_t depth) {
        for (std::size_t position = 0; position < commands.size() && !stopped;) {
            const std::uint32_t header = commands[position];
            if (header == 0x80000000u || Pm4PacketSizeDw(header) == 1u) {
                ++position;
                continue;
            }
            if ((header >> 30u) != 3u) {
                stopped = true;
                return;
            }
            const std::uint32_t length = Pm4PacketSizeDw(header);
            if (length < 2u || length > commands.size() - position) {
                stopped = true;
                return;
            }
            if (length > budget) {
                stopped = true;
                return;
            }
            budget -= length;
            const auto* packet = commands.data() + position;
            const auto body = commands.subspan(position + 1, length - 1);
            position += length;
            const std::uint32_t opcode = (header >> 8u) & 0xffu;
            if (opcode == kPm4Rewind) {
                // TOKEN-FIX8: REWIND is neither a walk stop nor a jump --
                // there is no target operand to follow. CP semantics
                // (read-only): pm4.h:69 IT_REWIND=0x59;
                // pm4Handlers.cpp:621-634 CpOpRewind requires header
                // 0xc0005900 and rejects any body word with bits outside
                // 0x81000000 ((buffer[0] & ~0x81000000u) != 0 exits), i.e.
                // only bit31 (valid, passed to WaitForRewind) and bit24
                // may be set -- lower 24 bits must be zero, so no
                // offset/address target exists to decode. The AGC builder
                // agrees: Patch/src/Rewind.cpp:13-17 writes only
                // state<<31 into cmd[1] of the 2-dword packet (builder
                // test tests/RewindPatch.cpp:31). Execution then moves
                // FORWARD: graphicsRun.cpp:1445-1454 WaitForRewind only
                // suspends when !valid (else CollectHotPageWrites), and
                // ProcessPm4 (graphicsRun.cpp:3119-3125) returns before
                // advancing cursor.offset_dw while suspended, then
                // advances past this packet to the following packet once
                // valid -- mirroring that, position already advanced by
                // `length` above, so simply continue (submitScan.cpp:
                // 49-52 stopping here is a conservative shadow-scan
                // terminal, not CP execution). The bit31 value at walk
                // time is irrelevant: this walk runs at the pre-CP
                // submit seam, and the CP suspends/resumes and still
                // executes the following packets. Do not stamp the
                // rewind itself. INDIRECT_BUFFER recursion re-enters this
                // same Walk per inner span, so a rewind inside an inner
                // buffer likewise continues within that inner span;
                // member data_addr (PGM state) persists across the rewind,
                // same stream. Guards (TOKEN-FIX8): follow only the exact
                // CP shape (header 0xc0005900 modulo the predicate bit
                // the CP masks off, 2 dwords, body bits subset of
                // 0x81000000), only while the per-walk follow cap
                // (kWalkMaxRewindFollows, shared across recursion) and
                // budget remain, and never the same REWIND packet address
                // twice this walk (bounded visited-position array; the
                // next position is strictly inside the current span by
                // construction -- position advanced past this packet
                // within `commands`). Any guard failure stops the whole
                // walk exactly as before. Budget: `length` was charged
                // above and each follow charges one extra dword.
                const std::uint64_t rewind_addr = reinterpret_cast<std::uint64_t>(packet);  // TOKEN-FIX8
                bool already_followed = false;  // TOKEN-FIX8
                for (std::uint32_t i = 0; i < rewinds_followed; ++i)  // TOKEN-FIX8
                    if (rewind_positions[i] == rewind_addr) already_followed = true;  // TOKEN-FIX8
                const bool shape_ok = (header & ~1u) == 0xc0005900u && body.size() == 1u &&  // TOKEN-FIX8: CpOpRewind exact header/size
                                      (body[0] & ~0x81000000u) == 0u;  // TOKEN-FIX8: CpOpRewind payload-bit mask
                if (!shape_ok || already_followed || rewinds_followed >= kWalkMaxRewindFollows || budget == 0u) {  // TOKEN-FIX8
                    stopped = true;  // TOKEN-FIX8: stop as before when not provably followable
                    return;  // TOKEN-FIX8
                }
                rewind_positions[rewinds_followed++] = rewind_addr;  // TOKEN-FIX8
                --budget;  // TOKEN-FIX8: charge per follow step (in addition to `length` above)
                continue;  // TOKEN-FIX8: follow the CP forward to the next packet (no target operand exists)
            }
            if (opcode == kPm4IndirectBuffer) {
                if (body.size() == 13u) {
                    // Branch form (submitScan mirror): conditional inner at
                    // body+10, chained inner at body+7.
                    if ((body[0] & 0x3u) == 2u && depth < kWalkMaxDepth) {
                        if (const auto inner = ResolveIndirect(body.data() + 10); !inner.empty())
                            Walk(inner, depth + 1);
                    }
                    commands = ResolveIndirect(body.data() + 7);
                    position = 0;
                } else if (body.size() == 3u) {
                    const bool chain = (body[2] & (1u << 20u)) != 0;
                    if (chain) {
                        commands = ResolveIndirect(body.data());
                        position = 0;
                    } else if (depth < kWalkMaxDepth) {
                        if (const auto inner = ResolveIndirect(body.data()); !inner.empty())
                            Walk(inner, depth + 1);
                    }
                } else {
                    stopped = true;
                    return;
                }
                continue;
            }
            switch (opcode) {
                // TOKEN-FIX4: PGM_LO/HI tracking (regs 0x20C/0x20D, pm4.h
                // COMPUTE_PGM_LO/HI; masks/shifts exactly as the CP handler
                // HwShSetCsRegister in pm4Handlers.cpp: LO keeps bits 0..7,
                // addr = value<<8 (bits 8..39); HI keeps all but bits 40..47,
                // addr |= (value&0xff)<<40). State persists across the whole
                // submit walk (member data_addr; INDIRECT_BUFFER recursion
                // shares it, in encounter order).
                // TOKEN-FIX5: CLEAR_STATE and NOP R_CONTEXT_STATE no longer
                // clear it (CP evidence below); only NOP R_DISPATCH_RESET
                // zeroes it (CpOpDispatchReset -> cp.Reset(), which resets
                // m_sh_ctx). Indirect SH writes are decoded (bounded).
                case kPm4SetShReg: {
                    if (body.size() >= 2u) {
                        for (std::size_t i = 1; i < body.size(); ++i) {
                            const std::uint32_t reg = body[0] + static_cast<std::uint32_t>(i - 1);
                            if (reg == kComputePgmLo) {
                                data_addr &= 0xFFFFFF00000000FFull;
                                data_addr |= static_cast<std::uint64_t>(body[i]) << 8u;
                            } else if (reg == kComputePgmHi) {
                                data_addr &= 0xFFFF00FFFFFFFFFFull;
                                data_addr |= (static_cast<std::uint64_t>(body[i]) & 0xffu) << 40u;
                            }
                        }
                    }
                    break;
                }
                case kPm4SetShRegIndirect: {
                    // TOKEN-FIX5: decode like CpOpIndirectShRegs
                    // (pm4Handlers.cpp:1195-1247) + LoadedRegisters (pm4.h):
                    // body must be exactly 4 dwords {addr_lo & ~3, addr_hi,
                    // control, count & 0x3fff}; the register data lives in
                    // guest memory at that address, either contiguous values
                    // from (control & 0xffff) upward or, when control bit 31
                    // is set, interleaved {reg_offset, value} pairs there.
                    // Registers are normalized by & ~0x70000000 (CP
                    // NormalizeRegisterOffset); entry 0xffffffff is skipped.
                    // Only COMPUTE_PGM_LO/HI entries apply (HwShSetCsRegister
                    // masks, identical to the direct case above); all other
                    // regs are ignored here. TOKEN-FIX6 (MINOR-1): malformed
                    // bodies (size != 4, null addr, unmapped, or over-budget;
                    // count == 0 still returns early CP-side, no stop) stop
                    // the whole walk (stopped=true, mirroring the CP abort in
                    // CpOpIndirectShRegs: EXIT on wrong length / null addr),
                    // retaining the prior data_addr (never zeroed); earlier
                    // dispatches in this walk keep their stamps.
                    if (body.size() != 4u) {
                        stopped = true;  // TOKEN-FIX6
                    } else {
                        const std::uint32_t count = body[3] & 0x3fffu;
                        if (count != 0u) {
                            const std::uint64_t address =
                                (body[0] & ~0x3ull) | (static_cast<std::uint64_t>(body[1]) << 32u);
                            const std::uint32_t control = body[2];
                            const bool interleaved = (control & 0x80000000u) != 0;
                            const std::uint32_t needed = interleaved ? count * 2u : count;
                            if (address == 0 || needed > budget ||
                                !Libs::LibKernel::Memory::IsFullyMapped(
                                    address, static_cast<std::size_t>(needed) * sizeof(std::uint32_t)) ||
                                Libs::LibKernel::Memory::MayFaultOnGpuRead(  // SHIM-WALK: see ResolveIndirect
                                    address, static_cast<std::uint64_t>(needed) * sizeof(std::uint32_t))) {
                                stopped = true;  // TOKEN-FIX6
                            } else {
                                budget -= needed;
                                const auto* data = reinterpret_cast<const std::uint32_t*>(address);
                                for (std::uint32_t i = 0; i < count; ++i) {
                                    const std::uint32_t raw =
                                        interleaved ? data[i * 2u] : (control & 0xffffu) + i;
                                    if (raw == 0xffffffffu) continue;
                                    const std::uint32_t reg = raw & ~0x70000000u;
                                    const std::uint32_t value =
                                        interleaved ? data[i * 2u + 1u] : data[i];
                                    if (reg == kComputePgmLo) {
                                        data_addr &= 0xFFFFFF00000000FFull;
                                        data_addr |= static_cast<std::uint64_t>(value) << 8u;
                                    } else if (reg == kComputePgmHi) {
                                        data_addr &= 0xFFFF00FFFFFFFFFFull;
                                        data_addr |= (static_cast<std::uint64_t>(value) & 0xffu) << 40u;
                                    }
                                }
                            }
                        }
                    }
                    break;
                }
                case kPm4SetUconfigReg:  // TOKEN-FIX6
                case kPm4SetUconfigRegIndex: {  // TOKEN-FIX6
                    // TOKEN-FIX6 (MAJOR-2): RESET_QUEUE mirror of
                    // CpOpSetUconfigReg (pm4Handlers.cpp:1443-1453, read-only)
                    // -> CommandProcessor::ResetQueue (graphicsRun.cpp:1114-
                    // 1128): ShState bit resets m_sh_ctx (cs_regs.data_addr).
                    // Short/malformed bodies are ignored (retain state),
                    // matching walk tolerance elsewhere. CP additionally
                    // requires (KYTY_PM4_R(cmd_id)==1 || IsAsyncComputeQueue());
                    // omitting that conjunct here over-approximates resets --
                    // accepted safe direction (may clear where CP retains,
                    // biasing stamps toward no-match, never inventing a PGM).
                    if (body.size() >= 2u && body[0] == kSqThreadTraceUserdata2 &&
                        (body[1] & 0xff000000u) == kUserdataTagResetQueue &&
                        (body[1] & kResetQueueShState) != 0u) {
                        data_addr = 0;
                        L3WalkSeedClear(queue);
                    }
                    break;
                }
                case kPm4ClearState:
                    // TOKEN-FIX5: retain data_addr. CP CpOpClearState
                    // (pm4Handlers.cpp:979) -> ApplyContextStateOperation(
                    // Clear) (graphicsRun.cpp:1130) resets only m_ctx;
                    // m_sh_ctx (holding cs_regs.data_addr) is untouched.
                    break;
                case kPm4Nop: {
                    const std::uint32_t r = (header >> 2u) & 0x3fu;
                    if (r == kPm4RDispatchReset) {
                        // TOKEN-FIX5: CpOpDispatchReset (pm4Handlers.cpp:601)
                        // -> cp.Reset() (graphicsRun.cpp:1091) resets
                        // m_sh_ctx/m_ucfg/m_ctx, so the walk state and the
                        // per-queue seed both go to 0.
                        data_addr = 0;
                        L3WalkSeedClear(queue);
                    }
                    // TOKEN-FIX5: R_CONTEXT_STATE retains data_addr: CP
                    // CpOpContextState (pm4Handlers.cpp:990) ->
                    // ApplyContextStateOperation Push/Pop/PushClear/Clear
                    // operate on m_ctx only (graphicsRun.cpp:1130-1150);
                    // m_sh_ctx is never touched.
                    break;
                }
                case kPm4DispatchDirect:
                    if (body.size() == 4u) NoteDispatch(packet, 5, BuilderDispatchKind::Direct);
                    break;
                case kPm4DispatchIndirect: {
                    if (header == 0xc0021600u && body.size() == 3u) {
                        const auto kind = (body[2] & kUseThreadDimensions) != 0
                                              ? BuilderDispatchKind::IndirectThreads
                                              : BuilderDispatchKind::Indirect;
                        NoteDispatch(packet, 4, kind);
                    } else if (header == 0xc0011600u && body.size() == 2u) {
                        const auto kind = (body[1] & kUseThreadDimensions) != 0
                                              ? BuilderDispatchKind::IndirectThreads
                                              : BuilderDispatchKind::Indirect;
                        NoteDispatch(packet, 3, kind);
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }
};

// TOKEN-FIX9 (6798 walk-no-rows, serials 620-4448 absent from
// builder-trace): no walk change. The serial is allocated below BEFORE
// Walk() (and after the enabled/file gates), so the gap serials entered
// this function and ran the walk; a per-submit Flush() drains the trace
// ring, so gap-wide Push drops would need >65536 rows in a single submit
// (largest observed mega: 18732). Zero rows therefore means these submits
// presented no exact-shape dispatch packet to the walk before a stop
// guard -- consistent with dispatch-less rewind/sync submits while the
// Cb builder kept minting into an under-construction buffer later
// submitted as the mega serials (mint is at packet-write time, not
// submit time; minted growth in the gap does not imply dispatched
// submits). A stop-before-first-dispatch variant cannot be excluded
// from the trace alone (no first-packet words are logged here); the
// discriminating evidence is the tap file's per-submit words. Ring
// progress is fixed independently in L3ShadowRecordToken (TOKEN-FIX9).
std::vector<L3StampedCandidate> TraceBuilderDispatches(const Packet& descriptor, std::uint32_t queue) {  // TOKEN-FIX5: queue threaded from SubmitDescriptor
    std::vector<L3StampedCandidate> candidates;
    if (!BuilderTraceEnabled() || descriptor.addr == nullptr || descriptor.dw_num == 0) return candidates;
    auto& trace = BuilderTrace();
    trace.Init();
    if (trace.file == nullptr) return candidates;
    try {
        BuilderTraceWalk walk;
        walk.queue = queue;  // TOKEN-FIX5
        walk.serial = trace.serial.fetch_add(1, std::memory_order_relaxed) + 1;
        if (auto* renderer = state().renderer.load(std::memory_order_acquire))
            walk.tick = renderer->GetCommandScheduler().CurrentTick();
        // TOKEN-FIX5: seed this walk's PGM state from the previous submit on
        // the same queue (CP m_sh_ctx likewise persists across submits on a
        // queue). Residual: GuestGpu::SuspendPoint (graphicsRun.cpp:2775,
        // cp.Reset() at :2791) resets m_sh_ctx CP-side with no packet in any
        // submit stream, so it is invisible to this walk; a stale seed then
        // stamps a data_addr the CP no longer has, which for that token
        // mismatches CP cs_regs.data_addr (biases toward no-match).
        // TOKEN-FIX6 (correction): no-match is not guaranteed -- the stale
        // value can coincide with a later dispatch's CP data (same RA/groups)
        // under cross-dispatch scan-pop matching, so do not rely on seed
        // correctness for suppression decisions (drain remains log-only; ack
        // identity checks mitigate).
        walk.data_addr = L3WalkSeedLoad(queue);
        const std::uint64_t outer = reinterpret_cast<std::uint64_t>(descriptor.addr);
        walk.visited.insert(((outer >> 2u) * 0x9e3779b97f4a7c15ull) ^ descriptor.dw_num);
        walk.Walk({descriptor.addr, descriptor.dw_num}, 0);
        L3WalkSeedStore(queue, walk.data_addr);  // TOKEN-FIX5: terminal seed for the next submit on this queue
        candidates = std::move(walk.suppress_candidates);
    } catch (...) {
        // Tracing must never disturb the submit path. Candidates collected
        // before the failure are dropped (drain then sees none / trace path
        // counts configuration doubt only); records already pushed to the
        // trace ring are still flushed below, exactly as in Phase 1.
        candidates.clear();
    }
    trace.Flush();
    return candidates;
}

}  // namespace

namespace {

// ---------------------------------------------------------------------------
// RG-INTEGRATE production render-graph recorder (record + match-log ONLY).
// Wired at SubmitDescriptor (after TapSubmit/TraceBuilderDispatches, before
// any guest submission): when KYTY_NATIVE_BACKEND_RENDER_GRAPH is enabled,
// walk this one guest submit's PM4 stream (same bounded shape as the L3
// builder-trace walk above: depth<=4, 4M-dword budget, mapped-only indirect
// dereference, cycle set, malformed/re-wind stops the walk), build one
// PassNodeDesc per guest op, and hand the segment to
// NativeBackend::RenderGraphRecorder::RecordSubmit. Nothing is suppressed
// or replayed: the submit proceeds unchanged (suppressed stays 0 by
// construction; see renderGraph.h replay-stub contract and
// RENDER_GRAPH.md §7).
//
// Identity available at this seam (and its limits, stated honestly):
//   * kind + dims/counts are decoded from the PM4 packet bodies exactly as
//     the CP handlers consume them (pm4Dispatch/pm4Handlers.cpp).
//   * guest_shader_addr is the CS (compute) / ES+PS (draws) data_addr
//     reconstructed from SET_SH_REG PGM_LO/HI writes *within this submit*
//     with the CP handlers' exact masks. Bindings set by earlier submits
//     are invisible here (recorded as 0), mirroring BuilderTraceWalk. The
//     host breadcrumb sh0 (module shader_hash) does NOT exist yet at this
//     seam -- it is minted CP-side after pipeline lookup -- so
//     PassNodeDesc::shader_hash stays 0 and fingerprints key on the guest
//     binding instead. Catalog templates pinning host hashes therefore do
//     not match submit-seam segments: a catalog hit from this seam
//     requires guest-addr-pinned templates (pin_guest_shader_addr, hash
//     unpinned), so the registered host-hash catalog is unreachable until
//     such templates exist and observed-ring repeats are the only
//     expected hit signal this phase. The recorder's MatchNodes scan is
//     retained (per-segment cost, expected miss) for that future case.
//     RG-ACT: the walk above already captures everything pinning needs
//     per step (guest_shader_addr/guest_shader2_addr from the tracked
//     PGM writes, dims/counts, queue) -- no walk change. The recorder
//     itself now registers a bounded pinned catalog entry on a
//     sequence's first exact observed repeat and reports later exact
//     repeats as pinned-catalog hits (reason=pinned-catalog-hit,
//     catalog= counter). Still record+log only: this seam's submit
//     always proceeds unchanged, suppressed stays 0.
//   * guest_pc: compute packets resolve via CaptureBuilderOrigin (exact
//     address+count+words), draws via CaptureDrawOrigin; 0 = no match.
//   * flags are PM4-derived synthetic bits defined below (the breadcrumb
//     host flag word is likewise CP-side only).
// Threading: submits may arrive on many guest threads. The walk is
// thread-local; classification is mutex-guarded inside the recorder with
// try_lock (contended => dropped+counted, never a long block); per-submit
// work is bounded by the walk budget and the recorder op cap.
namespace NB = Libs::Graphics::NativeBackend;

inline bool RenderGraphProductionEnabled() {
    static const bool enabled = NB::RenderGraphEnabledFromEnv();
    return enabled;
}

struct RenderGraphProducerState {
    NB::RenderGraph* graph = nullptr;
    NB::RenderGraphRecorder* recorder = nullptr;
    std::once_flag init_once;
    std::atomic<std::uint64_t> serial {0};

    void Init() {
        std::call_once(init_once, [this] {
            graph = new NB::RenderGraph(nullptr);
            graph->SetNativeReplayEnabled(false);  // shadow: never execute hooks/replay
            NB::RegisterObservedTemplates(*graph);
            recorder = new NB::RenderGraphRecorder(graph);
            std::fprintf(stderr, "[render-graph] production recorder enabled (record+match-log only; suppressed=0)\n");
            std::fflush(stderr);
        });
    }
};

RenderGraphProducerState& RenderGraphProducer() {
    static auto* producer = new RenderGraphProducerState();
    return *producer;
}

// PM4 constants mirrored from graphics/guest_gpu/pm4.h (same precedent as
// the builder-trace walk: no new include dependency for a logging walk).
constexpr std::uint32_t kRgDispatchDirect = 0x15;
constexpr std::uint32_t kRgDispatchIndirect = 0x16;
constexpr std::uint32_t kRgDrawIndirect = 0x24;
constexpr std::uint32_t kRgDrawIndexIndirect = 0x25;
constexpr std::uint32_t kRgDrawIndirectMulti = 0x2C;
constexpr std::uint32_t kRgDrawIndexAuto = 0x2D;
constexpr std::uint32_t kRgDrawIndex2 = 0x27;
constexpr std::uint32_t kRgDrawIndexOffset2 = 0x35;
constexpr std::uint32_t kRgDrawIndexIndirectMulti = 0x38;
constexpr std::uint32_t kRgDrawIndexMultiInst = 0x3A;
constexpr std::uint32_t kRgIndirectBuffer = 0x3F;
constexpr std::uint32_t kRgRewind = 0x59;
constexpr std::uint32_t kRgSetShRegIndirect = 0x63;
constexpr std::uint32_t kRgSetShReg = 0x76;
constexpr std::uint32_t kRgNumInstances = 0x2F;
constexpr std::uint32_t kRgClearState = 0x12;
constexpr std::uint32_t kRgPsPgmLo = 0x8;    // SPI_SHADER_PGM_LO_PS
constexpr std::uint32_t kRgPsPgmHi = 0x9;    // SPI_SHADER_PGM_HI_PS
constexpr std::uint32_t kRgEsPgmLo = 0xC8;   // SPI_SHADER_PGM_LO_ES
constexpr std::uint32_t kRgEsPgmHi = 0xC9;   // SPI_SHADER_PGM_HI_ES
constexpr std::uint32_t kRgCsPgmLo = 0x20C;  // COMPUTE_PGM_LO
constexpr std::uint32_t kRgCsPgmHi = 0x20D;  // COMPUTE_PGM_HI
constexpr std::uint32_t kRgUseThreadDimensions = 1u << 5u;
// Synthetic PM4-derived PassNodeDesc::flags bits (documented divergence
// from the CP-side breadcrumb Flag word, which needs host pipeline state):
constexpr std::uint32_t kRgFlagIndirect = 1u << 0;
constexpr std::uint32_t kRgFlagThreadDimensions = 1u << 1;
constexpr std::uint32_t kRgFlagIndexed = 1u << 2;
constexpr std::uint32_t kRgWalkBudgetDw = 1u << 22u;

struct RenderGraphWalk {
    std::uint64_t tick = 0;
    std::uint64_t serial = 0;
    std::uint32_t queue = 0;
    std::uint64_t cs_addr = 0, es_addr = 0, ps_addr = 0;
    std::uint32_t num_instances = 1;
    bool stopped = false;
    std::uint32_t budget = kRgWalkBudgetDw;
    std::unordered_set<std::uint64_t> visited;
    std::vector<NB::PassNodeDesc> ops;
    std::uint32_t overflow = 0;

    std::span<const std::uint32_t> ResolveIndirect(const std::uint32_t* body) {
        const std::uint64_t address = (body[0] & ~0x3ull) | (static_cast<std::uint64_t>(body[1]) << 32u);
        const std::uint32_t dwords = body[2] & 0xfffffu;
        if (address == 0 || dwords == 0 || dwords > budget) return {};
        const std::uint64_t key = ((address >> 2u) * 0x9e3779b97f4a7c15ull) ^ dwords;
        if (!visited.insert(key).second) return {};
        const std::uint64_t bytes = static_cast<std::uint64_t>(dwords) * sizeof(std::uint32_t);
        // SHIM-WALK: IsFullyMapped proves a guest mapping, not host readability (6803 ACCERR class)
        if (!Libs::LibKernel::Memory::IsFullyMapped(address, static_cast<std::size_t>(bytes)) ||
            Libs::LibKernel::Memory::MayFaultOnGpuRead(address, bytes)) return {};
        return {reinterpret_cast<const std::uint32_t*>(address), dwords};
    }

    void PushOp(const NB::PassNodeDesc& desc) {
        if (ops.size() < NB::RenderGraphRecorder::kMaxOpsPerSegment) {
            ops.push_back(desc);
        } else {
            ++overflow;
        }
    }

    void TrackShReg(std::uint32_t reg, std::uint32_t value) {
        // Exact masks of the CP PGM_LO/HI handlers (pm4Handlers.cpp).
        auto track = [](std::uint64_t& addr, bool lo, std::uint32_t v) {
            if (lo) {
                addr &= 0xFFFFFF00000000FFull;
                addr |= static_cast<std::uint64_t>(v) << 8u;
            } else {
                addr &= 0xFFFF00FFFFFFFFFFull;
                addr |= (static_cast<std::uint64_t>(v) & 0xffu) << 40u;
            }
        };
        switch (reg) {
            case kRgCsPgmLo: track(cs_addr, true, value); break;
            case kRgCsPgmHi: track(cs_addr, false, value); break;
            case kRgEsPgmLo: track(es_addr, true, value); break;
            case kRgEsPgmHi: track(es_addr, false, value); break;
            case kRgPsPgmLo: track(ps_addr, true, value); break;
            case kRgPsPgmHi: track(ps_addr, false, value); break;
            default: break;
        }
    }

    void ClearBindings() {
        cs_addr = es_addr = ps_addr = 0;
        num_instances = 1;
    }

    void NoteCompute(const std::uint32_t* packet, std::uint32_t count, NB::PassKind kind,
                     std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint32_t flags) {
        NB::PassNodeDesc desc;
        desc.kind = kind;
        desc.guest_shader_addr = cs_addr;
        desc.queue = queue;
        desc.flags = flags;
        desc.dim_x = x;
        desc.dim_y = y;
        desc.dim_z = z;
        desc.instance_count = 1;
        desc.tick = tick;
        desc.submit_serial = serial;
        desc.guest_pc = CaptureBuilderOrigin(packet, count);
        PushOp(desc);
    }

    void NoteDraw(std::span<const std::uint32_t> packet, NB::PassKind kind, std::uint32_t dim0,
                  std::uint32_t vertex_count, std::uint32_t index_count, std::uint32_t instance_count,
                  std::uint32_t flags) {
        NB::PassNodeDesc desc;
        desc.kind = kind;
        desc.guest_shader_addr = es_addr;
        desc.guest_shader2_addr = ps_addr;
        desc.queue = queue;
        desc.flags = flags;
        desc.dim_x = dim0;
        desc.dim_z = 1;
        desc.vertex_count = vertex_count;
        desc.index_count = index_count;
        desc.instance_count = instance_count;
        desc.tick = tick;
        desc.submit_serial = serial;
        desc.guest_pc = CaptureDrawOrigin(packet);
        PushOp(desc);
    }

    void Walk(std::span<const std::uint32_t> commands, std::uint32_t depth) {
        for (std::size_t position = 0; position < commands.size() && !stopped;) {
            const std::uint32_t header = commands[position];
            if (header == 0x80000000u || Pm4PacketSizeDw(header) == 1u) {
                // Skipped dwords consume budget too (RG walk only): without
                // this a guest stream of 1-dword packets could force a scan
                // of the full guest-controlled dw_num past the budget.
                if (budget == 0) {
                    stopped = true;
                    return;
                }
                --budget;
                ++position;
                continue;
            }
            if ((header >> 30u) != 3u) {
                stopped = true;
                return;
            }
            const std::uint32_t length = Pm4PacketSizeDw(header);
            if (length < 2u || length > commands.size() - position) {
                stopped = true;
                return;
            }
            if (length > budget) {
                stopped = true;
                return;
            }
            budget -= length;
            const auto* packet = commands.data() + position;
            const auto body = commands.subspan(position + 1, length - 1);
            position += length;
            const std::uint32_t opcode = (header >> 8u) & 0xffu;
            if (opcode == kRgRewind) {
                stopped = true;
                return;
            }
            if (opcode == kRgIndirectBuffer) {
                if (body.size() == 13u) {
                    if ((body[0] & 0x3u) == 2u && depth < 4u) {
                        if (const auto inner = ResolveIndirect(body.data() + 10); !inner.empty())
                            Walk(inner, depth + 1);
                    }
                    commands = ResolveIndirect(body.data() + 7);
                    position = 0;
                } else if (body.size() == 3u) {
                    const bool chain = (body[2] & (1u << 20u)) != 0;
                    if (chain) {
                        commands = ResolveIndirect(body.data());
                        position = 0;
                    } else if (depth < 4u) {
                        if (const auto inner = ResolveIndirect(body.data()); !inner.empty())
                            Walk(inner, depth + 1);
                    }
                } else {
                    stopped = true;
                    return;
                }
                continue;
            }
            switch (opcode) {
                case kRgSetShReg: {
                    if (!body.empty()) {
                        for (std::size_t i = 1; i < body.size(); ++i) {
                            TrackShReg(body[0] + static_cast<std::uint32_t>(i - 1), body[i]);
                        }
                    }
                    break;
                }
                case kRgSetShRegIndirect:
                    ClearBindings();  // staged writes are not decoded here
                    break;
                case kRgClearState:
                    ClearBindings();
                    break;
                case kPm4Nop:
                    if (((header >> 2u) & 0x3fu) == kPm4RContextState) ClearBindings();
                    break;
                case kRgNumInstances:
                    if (!body.empty()) num_instances = body[0];
                    break;
                case kRgDispatchDirect:
                    if (body.size() == 4u) {
                        NoteCompute(packet, 5, NB::PassKind::Compute, body[0], body[1], body[2], 0);
                    }
                    break;
                case kRgDispatchIndirect: {
                    std::uint32_t mode = 0;
                    std::uint32_t count = 0;
                    if (header == 0xc0021600u && body.size() == 3u) {
                        mode = body[2];
                        count = 4;
                    } else if (header == 0xc0011600u && body.size() == 2u) {
                        mode = body[1];
                        count = 3;
                    } else {
                        break;
                    }
                    const std::uint32_t flags = kRgFlagIndirect |
                        ((mode & kRgUseThreadDimensions) != 0 ? kRgFlagThreadDimensions : 0u);
                    NoteCompute(packet, count, NB::PassKind::ComputeIndirect, 0, 0, 0, flags);
                    break;
                }
                case kRgDrawIndex2:
                    if (header == 0xc0042700u && body.size() >= 5u) {
                        NoteDraw({packet, length}, NB::PassKind::DrawIndexed, body[3], 0, body[3],
                                 num_instances, kRgFlagIndexed);
                    }
                    break;
                case kRgDrawIndexOffset2:
                    if (header == 0xc0033500u && body.size() >= 4u) {
                        NoteDraw({packet, length}, NB::PassKind::DrawIndexed, body[2], 0, body[2],
                                 num_instances, kRgFlagIndexed);
                    }
                    break;
                case kRgDrawIndexMultiInst:
                    if (header == 0xc0073a00u && body.size() >= 8u) {
                        NoteDraw({packet, length}, NB::PassKind::DrawIndexed, body[6], 0, body[6],
                                 body[0], kRgFlagIndexed);
                    }
                    break;
                case kRgDrawIndexAuto:
                    if (header == 0xc0012d00u && body.size() >= 2u) {
                        NoteDraw({packet, length}, NB::PassKind::Draw, body[0], body[0], 0,
                                 num_instances, 0);
                    }
                    break;
                case kRgDrawIndirect:
                    if (header == 0xc0032400u && body.size() >= 4u) {
                        NoteDraw({packet, length}, NB::PassKind::Draw, 0, 0, 0, num_instances,
                                 kRgFlagIndirect);
                    }
                    break;
                case kRgDrawIndexIndirect:
                    if (header == 0xc0032500u && body.size() >= 4u) {
                        NoteDraw({packet, length}, NB::PassKind::DrawIndexed, 0, 0, 0, num_instances,
                                 kRgFlagIndirect | kRgFlagIndexed);
                    }
                    break;
                case kRgDrawIndirectMulti:
                    if (header == 0xc0082c00u && body.size() >= 9u) {
                        NoteDraw({packet, length}, NB::PassKind::Draw, 0, 0, 0, num_instances,
                                 kRgFlagIndirect);
                    }
                    break;
                case kRgDrawIndexIndirectMulti:
                    if (header == 0xc0083800u && body.size() >= 9u) {
                        NoteDraw({packet, length}, NB::PassKind::DrawIndexed, 0, 0, 0, num_instances,
                                 kRgFlagIndirect | kRgFlagIndexed);
                    }
                    break;
                default:
                    break;
            }
        }
    }
};

void RecordRenderGraphSubmit(const Packet& descriptor, std::uint32_t queue) {
    if (!RenderGraphProductionEnabled() || descriptor.addr == nullptr || descriptor.dw_num == 0) return;
    try {
        // Allocation + Init inside the try: allocation failure must never
        // throw across the shim boundary (call_once retry semantics are
        // preserved -- a throwing Init leaves the once_flag unconsumed).
        auto& producer = RenderGraphProducer();
        producer.Init();
        RenderGraphWalk walk;
        walk.serial = producer.serial.fetch_add(1, std::memory_order_relaxed) + 1;
        walk.queue = queue;
        if (auto* renderer = state().renderer.load(std::memory_order_acquire))
            walk.tick = renderer->GetCommandScheduler().CurrentTick();
        const std::uint64_t outer = reinterpret_cast<std::uint64_t>(descriptor.addr);
        walk.visited.insert(((outer >> 2u) * 0x9e3779b97f4a7c15ull) ^ descriptor.dw_num);
        walk.Walk({descriptor.addr, descriptor.dw_num}, 0);
        (void)producer.recorder->RecordSubmit(walk.ops, walk.tick, walk.serial, walk.overflow);
    } catch (...) {
        // Recording must never disturb the submit path.
    }
}

void TapSubmit(const Packet& descriptor, std::uint32_t queue, const void* host_ra) {
    auto& tap = Tap();
    tap.Init();
    if (tap.file == nullptr) return;
    const auto serial = tap.serial.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto guest_pc = CaptureSubmitOrigin(descriptor);
    // T2 flip joins: snapshot pending EOP flips before tap.mutex (lock order).
    std::vector<std::pair<std::uint32_t, AgcDriver::FlipInfo>> pending_flips;
    if (queue == 0 && descriptor.addr != nullptr) {
        std::lock_guard lock(state().eopMutex);
        for (const auto& flip : state().eopFlips) pending_flips.emplace_back(flip.token, flip.info);
    }
    auto& group_tls = g_tap_group;
    const std::uint64_t group_id = group_tls.id;
    const std::uint32_t group_index = group_tls.count != 0 ? group_tls.index++ : 0;
    const std::uint32_t group_count = group_tls.count;
    std::lock_guard lock(tap.mutex);
    // host_ra is a host-shim PC (ASLR; matches no guest dump segment) and is
    // recorded only under its own honest name. caller_pc is the guest PC from
    // the origin ring (0 = no builder origin recorded/matched).
    std::fprintf(tap.file,
                 "{\"serial\":%llu,\"queue\":%u,\"addr\":%llu,\"dw\":%u,\"caller_pc\":%llu,"
                 "\"caller_pc_source\":\"%s\",\"host_ra\":%llu",
                 static_cast<unsigned long long>(serial), queue,
                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(descriptor.addr)),
                 descriptor.dw_num,
                 static_cast<unsigned long long>(guest_pc),
                 guest_pc != 0 ? "builder_trace" : "unavailable",
                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(host_ra)));
    std::fprintf(tap.file, ",\"group\":%llu,\"group_index\":%u,\"group_count\":%u,\"stub_hits\":%llu,\"drops\":%llu",
                 static_cast<unsigned long long>(group_id), group_index, group_count,
                 static_cast<unsigned long long>(tap.stub_hits.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(tap.dropped.load(std::memory_order_relaxed)));
    if (queue == 0) {
        std::vector<std::uint32_t> tokens;
        tokens.reserve(pending_flips.size());
        for (const auto& [token, info] : pending_flips) tokens.push_back(token);
        const auto points = pending_flips.empty()
            ? std::vector<EopFlipPoint>{}
            : FindEopFlipPoints(std::span<const std::uint32_t>(descriptor.addr, descriptor.dw_num), tokens);
        std::fputs(",\"flip_join\":[", tap.file);
        bool first = true;
        for (const auto& point : points) {
            const auto found = std::find_if(pending_flips.begin(), pending_flips.end(),
                                            [&](const auto& pending) { return pending.first == point.token; });
            if (found == pending_flips.end()) continue;
            const auto& info = found->second;
            std::fprintf(tap.file, "%s{\"token\":%u,\"offset_dw\":%llu,\"handle\":%d,\"index\":%d,\"mode\":%d,\"argument\":%d}",
                         first ? "" : ",", point.token,
                         static_cast<unsigned long long>(point.end),
                         info.handle, info.index, info.mode, info.argument);
            first = false;
        }
        std::fputc(']', tap.file);
    }
    if (tap.words && descriptor.addr != nullptr) {
        std::fputs(",\"words\":\"", tap.file);
        for (std::uint32_t i = 0; i < descriptor.dw_num; ++i) {
            std::fprintf(tap.file, "%08x%s", descriptor.addr[i], i + 1 < descriptor.dw_num ? " " : "");
        }
        std::fputc('"', tap.file);
    }
    if (std::fputs("}\n", tap.file) == EOF) {
        tap.dropped.fetch_add(1, std::memory_order_relaxed);
    }
    if (tap.words) std::fflush(tap.file);
}

void SubmitDescriptor(const Packet& descriptor, std::uint32_t queue) {
    if (descriptor.flags != 0) throw std::runtime_error("nonzero submission flags are not implemented");
    if (queue != 0 && (queue < ComputeQueueBase || queue >= ComputeQueueBase + ComputeQueueCount)) {
        char text[160];
        std::snprintf(text, sizeof(text), "kyty GPU backend: queue 0x%x is outside Kyty's graphics queue and its 56 compute queues (0x20-0x57)", queue);
        throw std::runtime_error(text);
    }
    if (descriptor.dw_num == 0) return;
    if (descriptor.addr == nullptr) throw std::runtime_error("null command buffer");
    CheckGuestRange(descriptor.addr, std::size_t{descriptor.dw_num} * sizeof(std::uint32_t), alignof(std::uint32_t));
    // T0 tap: synchronous snapshot while the guest buffer is validated/live.
    TapSubmit(descriptor, queue, __builtin_return_address(0));
    // L3 builder trace: per-dispatch guest-PC records for this submit (no-op
    // single cached-bool check when KYTY_BUILDER_TRACE is off). Also returns
    // the Phase-2 stampable candidates for the drain decision below.
    const auto l3_stamped_candidates = TraceBuilderDispatches(descriptor, queue);  // TOKEN-FIX5: queue for per-queue walk seed
    // RG-INTEGRATE render-graph production recorder: record + match-log
    // only (no-op single cached-bool check when
    // KYTY_NATIVE_BACKEND_RENDER_GRAPH is off; never suppresses/replays).
    // Env rule here: unset/empty/0 = OFF, anything else = ON (unlike exact-"1" elsewhere).
    RecordRenderGraphSubmit(descriptor, queue);
    // L3 Phase-2 prep (section 11): submit-drain would-suppress decision,
    // LOG ONLY -- after the trace walk, before guest accept (Submit /
    // FrameRecorder below), and it never alters the span handed to either:
    // the untouched guest span is submitted in all cases and
    // suppress_applied stays 0. No-op single cached-bool check when
    // KYTY_L3_BUILDER_SUPPRESS != 1. Excision deferred to main (see
    // L3SuppressDrainDecide for the causality/lifetime reasons).
    L3SuppressDrainDecide(l3_stamped_candidates);
    const auto commands = std::span<const std::uint32_t>(descriptor.addr, descriptor.dw_num);
#if !defined(ANYPS5_KYTY_DLL)
    if (auto* recorder = AgcDriver::FrameRecorder::Active()) {
        recorder->Submit(descriptor, queue, [&] { return Submit(commands, queue); });
        return;
    }
#endif
    Submit(commands, queue);
}

}

}

namespace AgcDriver {

#if !defined(ANYPS5_KYTY_DLL)
bool IsFrameCaptureDriverMemory(std::uint64_t address, std::uint64_t bytes) {
    using namespace KytyShim::Entry;
    if (address < DriverMemoryAddress) return false;
    const auto offset = address - DriverMemoryAddress;
    return offset < DriverMemoryBytes && bytes <= DriverMemoryBytes - offset;
}

std::vector<std::uint32_t> FrameCapturePendingEopTokens() {
    auto& s = KytyShim::Entry::state();
    std::lock_guard lock(s.eopMutex);
    std::vector<std::uint32_t> tokens;
    tokens.reserve(s.eopFlips.size());
    for (const auto& flip : s.eopFlips) tokens.push_back(flip.token);
    return tokens;
}
#endif

std::uint64_t AgcTapBeginGroup(std::uint32_t count) {
    auto& tap = KytyShim::Entry::Tap();
    tap.Init();
    if (tap.file == nullptr) return 0;
    auto& tls = KytyShim::Entry::g_tap_group;
    tls.prev_id = tls.id; tls.prev_index = tls.index; tls.prev_count = tls.count;
    tls.id = tap.next_group.fetch_add(1, std::memory_order_relaxed) + 1;
    tls.index = 0; tls.count = count;
    return tls.id;
}

void AgcTapEndGroup() {
    auto& tls = KytyShim::Entry::g_tap_group;
    tls.id = tls.prev_id; tls.index = tls.prev_index; tls.count = tls.prev_count;
}

void AgcTapNoteStubBypass(const char* site) {
    auto& tap = KytyShim::Entry::Tap();
    tap.Init();
    const auto hits = tap.stub_hits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (tap.file == nullptr) return;
    std::lock_guard lock(tap.mutex);
    std::fprintf(tap.file, "{\"type\":\"stub\",\"site\":\"%s\",\"stub_hits\":%llu}\n",
                 site != nullptr ? site : "?", static_cast<unsigned long long>(hits));
    std::fflush(tap.file);
}

void Submit(const Packet* packet, std::uint32_t queue) try {
    KernelNoteGpuSubmit_nid_no_patch();
    KytyShim::Entry::CheckGuestRange(packet, sizeof(Packet), alignof(Packet));
    KytyShim::Entry::SubmitDescriptor(*packet, queue);
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

}

extern "C" void AgcDriverSubmitGraphics_nid_postfix(std::uint32_t* commands, std::uint32_t dwords) try {
    KernelNoteGpuSubmit_nid_no_patch();
    KytyShim::Entry::SubmitDescriptor(Packet{commands, dwords, 0, {}}, 0);
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

extern "C" void AgcDriverSuspendPoint_nid_postfix() try {
    const auto accept = [] {
        auto& s = KytyShim::Entry::state();
        std::shared_lock gate(s.gate);
        KytyShim::Entry::CheckStopping();
        auto& gpu = KytyShim::Entry::Gpu();
        gpu.SuspendPoint();
        KytyShim::Replay::NoteSubmission(gpu, 0);
    };
#if !defined(ANYPS5_KYTY_DLL)
    if (auto* recorder = AgcDriver::FrameRecorder::Active()) {
        recorder->Suspend(accept);
        return;
    }
#endif
    accept();
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

extern "C" bool AgcDriverHasStartupPipelineData_nid_postfix() {
    KytyShim::StartRuntime(!KytyShim::Replay::Tracking() || std::getenv("APS5_HEADLESS_PIPELINE_CACHE") != nullptr);
    return Libs::Graphics::PipelineCache::HasStartupPipelineData();
}

extern "C" bool AgcDriverWaitForStartupManifest_nid_postfix(std::uint32_t* done, std::uint32_t* total, bool* memoryPaused) try {
    auto& s = KytyShim::Entry::state();
    std::shared_lock gate(s.gate);
    KytyShim::Entry::CheckStopping();
    auto& cache = KytyShim::Entry::Renderer().GetPipelineCache();
    const char* requireReady = std::getenv("KYTY_STARTUP_REQUIRE_READY");
    const bool strict = requireReady != nullptr && std::string_view(requireReady) == "1";
    std::string failure;
    const bool ready = cache.WaitForStartupManifest(std::chrono::milliseconds(250), *done, *total, *memoryPaused,
                                                    strict ? &failure : nullptr);
    if (!failure.empty()) throw std::runtime_error(failure);
    return ready;
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

extern "C" void AgcDriverWaitIdle_nid_postfix() try {
    KytyShim::Replay::RequireNotHeld("AgcDriverWaitIdle");
    auto& s = KytyShim::Entry::state();
    std::shared_lock gate(s.gate);
    KytyShim::Entry::CheckStopping();
    if (!KytyShim::Entry::GpuStarted()) return;
    auto& renderer = KytyShim::Entry::Renderer();
    auto& gpu = renderer.GetGpu();
    gpu.WaitForIdle();
    gpu.SendCommandSync([&renderer] {
        auto& scheduler = renderer.GetCommandScheduler();
        if (scheduler.Active()) scheduler.Finish();
    });
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

extern "C" void AgcDriverPrestartGpu_nid_postfix() try {
    KytyShim::Entry::PrestartGpu();
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

extern "C" void AgcDriverShutdown_nid_postfix() {
    KytyShim::Entry::StopGpu();
}

extern "C" void AgcDriverSubmitFlip_nid_postfix(const AgcDriver::FlipInfo& info) try {
    const auto accept = [&] {
        auto& s = KytyShim::Entry::state();
        std::shared_lock gate(s.gate);
        KytyShim::Entry::CheckStopping();
        KytyShim::Entry::RequireOutput(info.handle, "flip references an unregistered video output");
        auto& gpu = KytyShim::Entry::Gpu();
        KytyShim::Present::SubmitCpuFlip(gpu, info);
        KytyShim::Replay::NoteSubmission(gpu, 0);
    };
#if !defined(ANYPS5_KYTY_DLL)
    if (auto* recorder = AgcDriver::FrameRecorder::Active()) {
        recorder->Flip(info, accept);
        return;
    }
#endif
    accept();
} catch (const ProcessShutdown&) {
    LibcAwaitExit_nid_postfix();
}

extern "C" std::uint32_t AgcDriverReserveEopFlip_nid_postfix(const AgcDriver::FlipInfo& info) {
    auto& s = KytyShim::Entry::state();
    KytyShim::Entry::CheckStopping();
    KytyShim::Entry::RequireOutput(info.handle, "EOP flip references an unregistered video output");
    const auto reserve = [&]() -> std::uint32_t {
        std::lock_guard lock(s.eopMutex);
        if (s.eopFlips.size() >= KytyShim::Entry::PendingEopFlipLimit) return 0;
        KytyShim::Entry::require(s.nextEopToken <= AgcDriver::EopFlipTokenLimit, "EOP flip token space exhausted");
        const auto token = s.nextEopToken++;
        s.eopFlips.push_back({token, info});
        return token;
    };
#if !defined(ANYPS5_KYTY_DLL)
    if (auto* recorder = AgcDriver::FrameRecorder::Active()) return recorder->ReserveEopFlip(info, reserve);
#endif
    return reserve();
}

extern "C" std::uint32_t AgcDriverReserveEopFlipAt_nid_postfix(const AgcDriver::FlipInfo& info, std::uint32_t token) {
    auto& s = KytyShim::Entry::state();
    KytyShim::Entry::CheckStopping();
    KytyShim::Entry::require(token >= AgcDriver::EopFlipTokenBase && token <= AgcDriver::EopFlipTokenLimit, "EOP flip token is out of range");
    KytyShim::Entry::RequireOutput(info.handle, "EOP flip references an unregistered video output");
    const auto reserve = [&]() -> std::uint32_t {
        std::lock_guard lock(s.eopMutex);
        const auto found = std::find_if(s.eopFlips.begin(), s.eopFlips.end(), [token](const KytyShim::Entry::PendingEopFlip& flip) { return flip.token == token; });
        if (found != s.eopFlips.end()) {
            const auto& reserved = found->info;
            KytyShim::Entry::require(reserved.handle == info.handle && reserved.index == info.index && reserved.mode == info.mode && reserved.argument == info.argument, "EOP flip token is reserved for a different flip");
            throw AgcDriver::EopFlipAlreadyReserved{};
        }
        if (s.eopFlips.size() >= KytyShim::Entry::PendingEopFlipLimit) return 0;
        s.eopFlips.push_back({token, info});
        s.nextEopToken = std::max(s.nextEopToken, token + 1);
        return token;
    };
#if !defined(ANYPS5_KYTY_DLL)
    if (auto* recorder = AgcDriver::FrameRecorder::Active()) return recorder->ReserveEopFlip(info, reserve);
#endif
    return reserve();
}

extern "C" void AgcDriverRegisterVideoOutput_nid_postfix(std::uint32_t handle, const std::shared_ptr<AgcDriver::IVideoOutput>& output) {
    KytyShim::Entry::require(output != nullptr, "null video output");
    KytyShim::Entry::CheckStopping();
    auto& s = KytyShim::Entry::state();
    const auto accept = [&] {
        std::lock_guard lock(s.outputsMutex);
        KytyShim::Entry::require(s.outputs.emplace(handle, output).second, "video output already registered");
    };
#if !defined(ANYPS5_KYTY_DLL)
    if (auto* recorder = AgcDriver::FrameRecorder::Active()) {
        recorder->RegisterVideoOutput(handle, accept);
        return;
    }
#endif
    accept();
}

extern "C" void AgcDriverUnregisterVideoOutput_nid_postfix(std::uint32_t handle, const std::shared_ptr<AgcDriver::IVideoOutput>& output) {
    auto& s = KytyShim::Entry::state();
    const auto accept = [&] {
        {
            std::lock_guard lock(s.outputsMutex);
            const auto found = s.outputs.find(handle);
            KytyShim::Entry::require(found != s.outputs.end() && found->second == output, "video output registration mismatch");
            s.outputs.erase(found);
        }
        std::lock_guard lock(s.eopMutex);
        std::erase_if(s.eopFlips, [handle](const KytyShim::Entry::PendingEopFlip& flip) { return flip.info.handle == handle; });
    };
#if !defined(ANYPS5_KYTY_DLL)
    if (auto* recorder = AgcDriver::FrameRecorder::Active()) {
        recorder->UnregisterVideoOutput(handle, accept);
        return;
    }
#endif
    accept();
}

extern "C" void* AgcDriverStaticTable_nid_postfix() {
    KytyShim::Entry::EnsureDriverMemory();
    return reinterpret_cast<void*>(KytyShim::Entry::FsTableAddress);
}

extern "C" void AgcDriverPrepareCommandWrite_nid_no_patch(std::uint64_t address, std::size_t bytes) {
    static_cast<void>(address);
    static_cast<void>(bytes);
}

extern "C" void AgcDriverRecordComputePacketOrigin_nid_no_patch(const std::uint32_t* packet, std::uint32_t count,
                                                                std::uint64_t callerReturn) {
    Libs::Graphics::ComputeDispatchTrace::Record(packet, count, callerReturn);
    // L3 builder trace: same guest RA, own exact-match ring (no-op when
    // KYTY_BUILDER_TRACE is off). Guest-side caller is libSceAgc TraceDispatch
    // (stub30/39/61 builders), gated there by KYTY_COMPUTE_DISPATCH_ORIGINS=1.
    KytyShim::Entry::RecordBuilderOrigin(packet, count, callerReturn);
}

// L3 shadow tokens (Phase 1, shadow only): mint is called by the stub30
// builder (libSceAgc Cb/src/Dispatch.cpp) after Emit, never instead of it;
// consume/counters are called by the CP-side DispatchDirect 817d gate in
// renderCompute.cpp. All three are no-ops unless KYTY_L3_BUILDER_SHADOW=1.
extern "C" void AgcDriverL3BuilderShadowRecord_nid_no_patch(const std::uint32_t* packet, std::uint64_t callerReturn,
                                                            std::uint64_t dataAddr, std::uint32_t threadGroupX,
                                                            std::uint32_t threadGroupY, std::uint32_t threadGroupZ) {
    KytyShim::Entry::L3ShadowRecordToken(packet, callerReturn, dataAddr, threadGroupX, threadGroupY, threadGroupZ);
}

// ENC-M1: legacy bare pop (see L3ShadowConsumeToken). Kept for compatibility;
// new consume sites must peek-then-consume-if-seq instead.
extern "C" bool AgcDriverL3BuilderShadowConsumeNext_nid_no_patch(std::uint64_t* builderSeq,
                                                                 std::uint64_t* submitSerial, std::uint32_t* ordinal,
                                                                 std::uint64_t* dataAddr, std::uint64_t* callerReturn,
                                                                 std::uint32_t* stamped) {
    return KytyShim::Entry::L3ShadowConsumeToken(builderSeq, submitSerial, ordinal, dataAddr, callerReturn, stamped);
}

// ENC-M1: strong symbols like ConsumeNext. PeekNext returns the head token's
// fields (packet_addr, caller_return, data_addr, builder_seq, submit_serial,
// ordinal, stamped, groups[0..2], stamped_data_addr) without popping; false
// iff the ring is empty. ConsumeIfSeq pops only when the head builder_seq
// matches. TOKEN-FIX4: trailing stampedDataAddr out-param.
extern "C" bool AgcDriverL3BuilderShadowPeekNext_nid_no_patch(std::uint64_t* packetAddr, std::uint64_t* callerReturn,
                                                              std::uint64_t* dataAddr, std::uint64_t* builderSeq,
                                                              std::uint64_t* submitSerial, std::uint32_t* ordinal,
                                                              std::uint32_t* stamped, std::uint32_t* groups,
                                                              std::uint64_t* stampedDataAddr) {  // TOKEN-FIX4
    return KytyShim::Entry::L3ShadowPeekToken(packetAddr, callerReturn, dataAddr, builderSeq, submitSerial, ordinal,
                                              stamped, groups, stampedDataAddr);  // TOKEN-FIX4
}

extern "C" bool AgcDriverL3BuilderShadowConsumeIfSeq_nid_no_patch(std::uint64_t builderSeq) {
    return KytyShim::Entry::L3ShadowConsumeIfSeqToken(builderSeq);
}

// TOKEN-FIX-6792: strong symbol like PeekNext/ConsumeIfSeq above. Pops the
// head only if builderSeq matches (no ack written, consumed not incremented;
// stale_dropped increments). Callers must apply the K=16 stale-head policy.
extern "C" bool AgcDriverL3BuilderShadowDropHeadIfSeq_nid_no_patch(std::uint64_t builderSeq) {
    return KytyShim::Entry::L3ShadowDropHeadIfSeqToken(builderSeq);
}

// TOKEN-SCANPOP: strong symbol like PeekNext/ConsumeIfSeq above. Scan-pop
// consume: first stamped token in ring order matching (dataAddr, callerRa,
// raw groups) is tombstoned + kind=1 acked exactly as on a ConsumeIfSeq pop.
// groups are RAW dispatch thread counts (builder threadGroup* domain).
extern "C" bool AgcDriverL3BuilderShadowConsumeMatching_nid_no_patch(std::uint64_t dataAddr, std::uint64_t callerRa,
                                                                    const std::uint32_t* groups, std::uint64_t* packetAddr,
                                                                    std::uint64_t* callerReturn, std::uint64_t* tokenDataAddr,
                                                                    std::uint64_t* builderSeq, std::uint64_t* submitSerial,
                                                                    std::uint32_t* ordinal, std::uint64_t* stampedDataAddr) {
    return KytyShim::Entry::L3ShadowConsumeMatchingToken(dataAddr, callerRa, groups, packetAddr, callerReturn,
                                                         tokenDataAddr, builderSeq, submitSerial, ordinal, stampedDataAddr);
}

extern "C" void AgcDriverL3BuilderShadowCounters_nid_no_patch(std::uint64_t* minted, std::uint64_t* dropped,
                                                              std::uint64_t* rejectedAddr, std::uint64_t* unresolved,
                                                              std::uint64_t* stamped) {
    KytyShim::Entry::L3ShadowCounters(minted, dropped, rejectedAddr, unresolved, stamped);
}

// L3 Phase-2 prep (section 11): explicit CP ack (kind=2, "matched AND native
// op recorded"). Strong definition here, no caller in this workstream
// (renderCompute.cpp is read-only for ENC-PHASE2; main wires the call there
// when excision is implemented). No-op unless KYTY_L3_BUILDER_SUPPRESS=1 and
// KYTY_L3_BUILDER_SHADOW=1.
extern "C" void AgcDriverL3BuilderShadowAck_nid_no_patch(std::uint64_t submitSerial, std::uint32_t ordinal,
                                                         std::uint64_t builderSeq, std::uint64_t dataAddr) {
    KytyShim::Entry::L3ShadowAckToken(submitSerial, ordinal, builderSeq, dataAddr);
}

// T0 guest-PC origin: guest builders record submit-span origins here; the
// KYTY_AGC_TAP tap captures them at SubmitDescriptor on exact word match.
extern "C" void AgcDriverRecordSubmitOrigin_nid_no_patch(const std::uint32_t* packet, std::uint32_t count,
                                                         std::uint64_t callerReturn) {
    KytyShim::Entry::RecordSubmitOrigin(packet, count, callerReturn);
}

// H-C3 draw origin (guest DcbDraw TraceDraw; capture at CP draw resolution).
extern "C" void AgcDriverRecordDrawOrigin_nid_no_patch(const std::uint32_t* packet, std::uint32_t count,
                                                       std::uint64_t callerReturn) {
    KytyShim::Entry::RecordDrawOrigin(packet, count, callerReturn);
}

extern "C" void AgcDriverNoteCommandSegment_nid_no_patch(std::uint64_t address, std::size_t bytes) {
    if (auto* renderer = KytyShim::Entry::state().renderer.load(std::memory_order_acquire)) {
        renderer->GetBufferCache().NoteCommandSegment(address, bytes);
    }
}

extern "C" void AgcDriverStoreGuestLabel_nid_postfix(std::uint64_t* pointer, std::uint64_t value) {
    KytyShim::Entry::CheckMappedRange(pointer, sizeof(*pointer), std::atomic_ref<std::uint64_t>::required_alignment);
    const auto address = reinterpret_cast<std::uint64_t>(pointer);
    {
        const GuestArena::HostWrite prepared(pointer, sizeof(*pointer));
        std::atomic_ref(*pointer).store(value, std::memory_order_release);
    }
    Libs::LibKernel::Memory::NoteEmulatorWrite(address, sizeof(*pointer));
}

extern "C" void AgcDriverLockVulkanLoader_nid_postfix() {
    KytyShim::Entry::state().vulkanLoader.lock();
}

extern "C" void AgcDriverUnlockVulkanLoader_nid_postfix() {
    KytyShim::Entry::state().vulkanLoader.unlock();
}

#include "prx/libc/include/CrashText.hpp"

#if defined(ANYPS5_KYTY)
// Watchdog snapshot accessor for libc's fatal-signal handler (declared in
// CrashText.hpp, included just above; this TU previously did not include
// it). Defined here, in a TU linked directly into libSceAgcDriver.prx at
// default visibility like the AgcDriverL3BuilderShadow*_nid_no_patch
// tokens above, so it lands in .dynsym and libc.prx's weak reference
// resolves at load; defining it in graphicsRun.cpp (hidden-visibility
// kyty_gpu archive) left it a local 't' symbol and the weak reference
// resolved to null (run 6793: watchdog valid=0). Reads only the extern
// mirror atomics (Libs::Graphics::g_blocked_wait_mirror, declared in
// commandProcessor.h, written by GuestGpu::RecordBlockedWait in
// graphicsRun.cpp): lock-free seqlock reads mirroring BlockedWaits,
// bounded to 3 attempts per queue. Returns the lowest-index queue with a
// seqlock-consistent, non-zero blocked wait by value; otherwise a zeroed
// snapshot with valid=0. No locks, allocations, or logging, so it is
// async-signal-safe to call. In DLL mode this TU is replaced by DllHost
// and the accessor is absent there too, so libc's weak reference stays
// null and CrashReport's valid=0 fallback is preserved unchanged.
extern "C" crash_text::BlockedWaitSnapshot KytyBlockedWaitSnapshot_nid_no_patch() {
    crash_text::BlockedWaitSnapshot snapshot {};
    for (std::size_t queue = 0; queue < Libs::Graphics::g_blocked_wait_mirror.size(); queue++) {
        const auto& slot = Libs::Graphics::g_blocked_wait_mirror[queue];
        for (int attempt = 0; attempt < 3; attempt++) {
            const auto before = slot.sequence.load(std::memory_order_acquire);
            if ((before & 1u) != 0) {
                continue;
            }
            const auto address   = slot.address.load(std::memory_order_relaxed);
            const auto reference = slot.reference.load(std::memory_order_relaxed);
            const auto mask      = slot.mask.load(std::memory_order_relaxed);
            const auto shape     = slot.shape.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (slot.sequence.load(std::memory_order_relaxed) != before) {
                continue;
            }
            if (address == 0) {
                break;
            }
            snapshot.address   = address;
            snapshot.reference = reference;
            snapshot.mask      = mask;
            snapshot.function  = static_cast<std::uint32_t>(shape);
            snapshot.bytes     = static_cast<std::uint32_t>(shape >> 32u);
            snapshot.queue     = static_cast<std::uint32_t>(queue);
            snapshot.valid     = 1;
            return snapshot;
        }
    }
    return snapshot;
}
#endif
