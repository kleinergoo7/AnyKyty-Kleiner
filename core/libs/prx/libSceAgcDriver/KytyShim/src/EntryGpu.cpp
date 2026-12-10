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
                         "\"data_addr\":%llu,\"guest_pc\":%llu}\n",
                         static_cast<unsigned long long>(record.tick),
                         static_cast<unsigned long long>(record.submit_serial), record.ordinal, kind,
                         static_cast<unsigned long long>(record.data_addr),
                         static_cast<unsigned long long>(record.guest_pc));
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
// L3 shadow tokens (ENC-IMPL Phase 1, ENCLOSING_ROUTINES_2.md section 10).
// The stub30 builder (libSceAgc Cb/src/Dispatch.cpp, sceAgcCbDispatch) mints
// one token per RA-matching 1x1x1 dispatch when KYTY_L3_BUILDER_SHADOW=1,
// WITHOUT suppressing the PM4 packet (shadow only, Phase 1). The mint gate
// rechecked here is caller RA == private const AND builder-derived
// data_addr == expected (env KYTY_L3_BUILDER_SHADOW_DATA_ADDR override,
// default the run-6768 builder-trace 817d cluster address; data_addr may
// vary per run/ASLR, the CP-side shader-hash comparison in renderCompute.cpp
// is the authoritative registry lookup). Tokens enter a bounded FIFO ring
// (try_lock mint: guest builder threads never block, drops are counted);
// at the submit seam, TraceBuilderDispatches stamps each queued token with
// (submit_serial, ordinal) by exact packet address; the CP-side consumer
// (RenderExecutor::DispatchDirect 817d gate) pops tokens in order and logs
// alignment against the live dispatch (hash, builder RA, cs data_addr).
// No suppression happens anywhere in Phase 1.
inline constexpr std::uint64_t L3ShadowBuilderRa = 0x9330eb6ull;  // private const, keep in sync with prefixScan.h kPrefixScanDominantBuilderRa and Cb/Dispatch.cpp

inline bool L3ShadowEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("KYTY_L3_BUILDER_SHADOW");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return enabled;
}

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
    std::uint64_t caller_return = 0;
    std::uint64_t data_addr = 0;
    std::uint64_t builder_seq = 0;
    std::uint64_t submit_serial = 0;  // 0 until stamped at the submit seam
    std::uint32_t ordinal = 0;        // builder-trace ordinal-in-submit
    std::uint32_t stamped = 0;
    std::uint32_t groups[3] = {0, 0, 0};
};

struct L3ShadowState {
    inline static constexpr std::size_t RingSlots = 4096;
    std::array<L3ShadowToken, RingSlots> ring{};
    std::mutex mutex;  // mint (try_lock) / stamp / consume; never nested inside other EntryGpu locks
    std::uint64_t ring_head = 0;  // accepted mints (monotonic)
    std::uint64_t ring_tail = 0;  // consumed pops (monotonic)
    std::atomic<std::uint64_t> next_seq {0};
    std::atomic<std::uint64_t> minted {0};
    std::atomic<std::uint64_t> dropped {0};
    std::atomic<std::uint64_t> rejected_ra {0};
    std::atomic<std::uint64_t> rejected_addr {0};
    std::atomic<std::uint64_t> unresolved {0};
    std::atomic<std::uint64_t> stamped {0};
    std::atomic<std::uint64_t> consumed {0};
};

L3ShadowState& L3Shadow() {
    static L3ShadowState state;
    return state;
}

void L3ShadowRecordToken(const std::uint32_t* packet, std::uint64_t caller_return, std::uint64_t data_addr,
                         std::uint32_t thread_group_x, std::uint32_t thread_group_y, std::uint32_t thread_group_z) {
    if (!L3ShadowEnabled() || packet == nullptr) return;
    auto& state = L3Shadow();
    if (caller_return != L3ShadowBuilderRa) {
        state.rejected_ra.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (data_addr == 0) {
        state.unresolved.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (data_addr != L3ShadowExpectedDataAddr()) {
        state.rejected_addr.fetch_add(1, std::memory_order_relaxed);
        return;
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
    if (!lock.owns_lock() || state.ring_head - state.ring_tail >= L3ShadowState::RingSlots) {
        state.dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    state.ring[state.ring_head % L3ShadowState::RingSlots] = token;
    ++state.ring_head;
    state.minted.fetch_add(1, std::memory_order_relaxed);
}

// Stamp the oldest still-queued token for this exact packet address with the
// submit-seam (submit_serial, ordinal). Called from the builder-trace walk
// after CaptureBuilderOrigin/Push have released their locks (no nesting).
void L3ShadowStampToken(std::uint64_t packet_addr, std::uint64_t submit_serial, std::uint32_t ordinal) {
    if (!L3ShadowEnabled() || packet_addr == 0) return;
    auto& state = L3Shadow();
    std::lock_guard lock(state.mutex);
    for (std::uint64_t index = state.ring_tail; index < state.ring_head; ++index) {
        auto& token = state.ring[index % L3ShadowState::RingSlots];
        if (token.packet_addr == packet_addr && token.stamped == 0) {
            token.submit_serial = submit_serial;
            token.ordinal = ordinal;
            token.stamped = 1;
            state.stamped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

bool L3ShadowConsumeToken(std::uint64_t* builder_seq, std::uint64_t* submit_serial, std::uint32_t* ordinal,
                          std::uint64_t* data_addr, std::uint64_t* caller_return, std::uint32_t* stamped) {
    auto& state = L3Shadow();
    std::lock_guard lock(state.mutex);
    if (state.ring_tail >= state.ring_head) return false;
    const auto& token = state.ring[state.ring_tail % L3ShadowState::RingSlots];
    if (builder_seq != nullptr) *builder_seq = token.builder_seq;
    if (submit_serial != nullptr) *submit_serial = token.submit_serial;
    if (ordinal != nullptr) *ordinal = token.ordinal;
    if (data_addr != nullptr) *data_addr = token.data_addr;
    if (caller_return != nullptr) *caller_return = token.caller_return;
    if (stamped != nullptr) *stamped = token.stamped;
    state.ring[state.ring_tail % L3ShadowState::RingSlots] = L3ShadowToken{};
    ++state.ring_tail;
    state.consumed.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void L3ShadowCounters(std::uint64_t* minted, std::uint64_t* dropped, std::uint64_t* rejected_addr,
                      std::uint64_t* unresolved, std::uint64_t* stamped) {
    auto& state = L3Shadow();
    if (minted != nullptr) *minted = state.minted.load(std::memory_order_relaxed);
    if (dropped != nullptr) *dropped = state.dropped.load(std::memory_order_relaxed);
    if (rejected_addr != nullptr) *rejected_addr = state.rejected_addr.load(std::memory_order_relaxed);
    if (unresolved != nullptr) *unresolved = state.unresolved.load(std::memory_order_relaxed);
    if (stamped != nullptr) *stamped = state.stamped.load(std::memory_order_relaxed);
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
constexpr std::uint32_t kPm4Nop = 0x10;
constexpr std::uint32_t kPm4RContextState = 0x1A;  // pm4.h R_CONTEXT_STATE
constexpr std::uint32_t kComputePgmLo = 0x20C;     // pm4.h COMPUTE_PGM_LO
constexpr std::uint32_t kComputePgmHi = 0x20D;     // pm4.h COMPUTE_PGM_HI
constexpr std::uint32_t kUseThreadDimensions = 1u << 5u;  // COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS
constexpr std::uint32_t kWalkMaxDepth = 4;
constexpr std::uint32_t kWalkBudgetDw = 1u << 22u;

std::uint32_t Pm4PacketSizeDw(std::uint32_t header) {
    if ((header & 0x3fffff00u) == 0x3fff1000u) return 1u;
    if ((header >> 30u) == 0u) return ((header >> 16u) & 0x3fffu) + 1u;
    return ((header >> 16u) & 0x3fffu) + 2u;
}

struct BuilderTraceWalk {
    std::uint64_t tick = 0;
    std::uint64_t serial = 0;
    std::uint32_t ordinal = 0;
    std::uint64_t data_addr = 0;
    bool stopped = false;
    std::uint32_t budget = kWalkBudgetDw;
    std::unordered_set<std::uint64_t> visited;

    // Resolve an INDIRECT_BUFFER body {addr_lo, addr_hi, control}; empty span
    // (and no state change) when unmapped/zero/over-budget/already visited.
    std::span<const std::uint32_t> ResolveIndirect(const std::uint32_t* body) {
        const std::uint64_t address = (body[0] & ~0x3ull) | (static_cast<std::uint64_t>(body[1]) << 32u);
        const std::uint32_t dwords = body[2] & 0xfffffu;
        if (address == 0 || dwords == 0 || dwords > budget) return {};
        const std::uint64_t key = ((address >> 2u) * 0x9e3779b97f4a7c15ull) ^ dwords;
        if (!visited.insert(key).second) return {};
        const std::uint64_t bytes = static_cast<std::uint64_t>(dwords) * sizeof(std::uint32_t);
        if (!Libs::LibKernel::Memory::IsFullyMapped(address, static_cast<std::size_t>(bytes))) return {};
        return {reinterpret_cast<const std::uint32_t*>(address), dwords};
    }

    void NoteDispatch(const std::uint32_t* packet, std::uint32_t count, BuilderDispatchKind kind) {
        BuilderTraceRecord record;
        record.tick = tick;
        record.submit_serial = serial;
        record.ordinal = ordinal++;
        record.kind = kind;
        record.data_addr = data_addr;
        record.guest_pc = CaptureBuilderOrigin(packet, count);
        BuilderTrace().Push(record);
        // L3 shadow token stamp (Phase 1): bind the queued builder token for
        // this exact packet to (submit_serial, ordinal) at the submit seam.
        // Sequential after the origin/trace locks above (no lock nesting);
        // no-ops unless KYTY_L3_BUILDER_SHADOW=1 and RA+data_addr both match.
        if (L3ShadowEnabled() && kind == BuilderDispatchKind::Direct &&
            record.guest_pc == L3ShadowBuilderRa && record.data_addr == L3ShadowExpectedDataAddr()) {
            L3ShadowStampToken(reinterpret_cast<std::uint64_t>(packet), record.submit_serial, record.ordinal);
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
                stopped = true;
                return;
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
                case kPm4SetShRegIndirect:
                    data_addr = 0;  // staged writes are not decoded here
                    break;
                case kPm4ClearState:
                    data_addr = 0;
                    break;
                case kPm4Nop:
                    if (((header >> 2u) & 0x3fu) == kPm4RContextState) data_addr = 0;
                    break;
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

void TraceBuilderDispatches(const Packet& descriptor) {
    if (!BuilderTraceEnabled() || descriptor.addr == nullptr || descriptor.dw_num == 0) return;
    auto& trace = BuilderTrace();
    trace.Init();
    if (trace.file == nullptr) return;
    try {
        BuilderTraceWalk walk;
        walk.serial = trace.serial.fetch_add(1, std::memory_order_relaxed) + 1;
        if (auto* renderer = state().renderer.load(std::memory_order_acquire))
            walk.tick = renderer->GetCommandScheduler().CurrentTick();
        const std::uint64_t outer = reinterpret_cast<std::uint64_t>(descriptor.addr);
        walk.visited.insert(((outer >> 2u) * 0x9e3779b97f4a7c15ull) ^ descriptor.dw_num);
        walk.Walk({descriptor.addr, descriptor.dw_num}, 0);
    } catch (...) {
        // Tracing must never disturb the submit path.
    }
    trace.Flush();
}

}  // namespace

namespace {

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
    // single cached-bool check when KYTY_BUILDER_TRACE is off).
    TraceBuilderDispatches(descriptor);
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

extern "C" bool AgcDriverL3BuilderShadowConsumeNext_nid_no_patch(std::uint64_t* builderSeq,
                                                                 std::uint64_t* submitSerial, std::uint32_t* ordinal,
                                                                 std::uint64_t* dataAddr, std::uint64_t* callerReturn,
                                                                 std::uint32_t* stamped) {
    return KytyShim::Entry::L3ShadowConsumeToken(builderSeq, submitSerial, ordinal, dataAddr, callerReturn, stamped);
}

extern "C" void AgcDriverL3BuilderShadowCounters_nid_no_patch(std::uint64_t* minted, std::uint64_t* dropped,
                                                              std::uint64_t* rejectedAddr, std::uint64_t* unresolved,
                                                              std::uint64_t* stamped) {
    KytyShim::Entry::L3ShadowCounters(minted, dropped, rejectedAddr, unresolved, stamped);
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
