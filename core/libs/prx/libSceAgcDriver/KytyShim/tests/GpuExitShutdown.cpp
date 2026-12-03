#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceVideoOut/include/Output.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "tests/VideoOutTestEnvironment.hpp"

#include <windows.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {

constexpr std::size_t BlockBytes = 64 * 1024;
constexpr std::uintptr_t FixtureAddress = 0x200800000ull;
constexpr std::uint32_t ItNop = 0x10;
constexpr std::uint32_t ItWaitRegMem = 0x3c;
constexpr std::uint32_t UnhandledNopCode = 0x3f;
constexpr std::uint32_t WaitMemoryEqual = 0x13;
constexpr std::size_t CommandWord = 256;
constexpr std::size_t LabelWord = 1024;
constexpr DWORD KytyExitCode = 321;
constexpr DWORD ChildTimeoutMs = 25000;
constexpr const char* Started = "gpu-exit-shutdown: the Kyty GPU runs";
constexpr const char* ExitQueued = "gpu-exit-shutdown: the GPU thread decodes a packet Kyty stops on";
constexpr const char* WaitParked = "gpu-exit-shutdown: the GPU waits on a label nothing will write";
constexpr const char* WindowClosed = "gpu-exit-shutdown: WM_CLOSE posted to the VideoOut window";
constexpr const char* ModuleTeardown = "process exit (static destruction)";

void Require(bool passed, const char* message) {
    if (!passed) throw std::runtime_error(message);
}

void Say(const char* text) {
    std::fprintf(stderr, "%s\n", text);
    std::fflush(stderr);
}

std::uint32_t Pm4(std::uint32_t length, std::uint32_t op, std::uint32_t code) {
    return 0xc0000000u | ((length - 2u) & 0x3fffu) << 16u | (op & 0xffu) << 8u | (code & 0x3fu) << 2u;
}

std::uint32_t* GuestBlock() {
    auto* memory = static_cast<std::uint32_t*>(GuestArena::GuestArenaAllocateAtOrAbove_nid_postfix(FixtureAddress, BlockBytes, BlockBytes));
    Require(memory != nullptr, "cannot allocate guest memory");
    GuestArena::GuestArenaCommit_nid_postfix(memory, BlockBytes, 0x04, BlockBytes);
    GuestAllocations::Mutation registration;
    registration.Add(memory, BlockBytes, true, true, true);
    return memory;
}

std::optional<VideoOutTestEnvironment> g_environment;

std::uint32_t* StartGpu() {
    g_environment.emplace();
    Require(sceVideoOutOpen(255, 0, 0, nullptr) > 0, "sceVideoOutOpen failed");
    auto* memory = GuestBlock();
    auto* nop = memory + CommandWord;
    nop[0] = Pm4(2, ItNop, 0);
    nop[1] = 0;
    AgcDriverSubmitGraphics_nid_postfix(nop, 2);
    AgcDriverWaitIdle_nid_postfix();
    Say(Started);
    return memory;
}

[[noreturn]] void ChildExit() {
    auto* memory = StartGpu();
    auto* packet = memory + CommandWord;
    packet[0] = Pm4(2, ItNop, UnhandledNopCode);
    packet[1] = 0;
    Say(ExitQueued);
    AgcDriverSubmitGraphics_nid_postfix(packet, 2);
    for (;;) Sleep(INFINITE);
}

BOOL CALLBACK CloseOwnWindow(HWND window, LPARAM closed) {
    DWORD process = 0;
    GetWindowThreadProcessId(window, &process);
    if (process != GetCurrentProcessId() || !IsWindowVisible(window)) return TRUE;
    if (PostMessageW(window, WM_CLOSE, 0, 0)) ++*reinterpret_cast<int*>(closed);
    return TRUE;
}

[[noreturn]] void ChildClose() {
    auto* memory = StartGpu();
    auto* label = memory + LabelWord;
    *label = 0;
    const auto address = reinterpret_cast<std::uint64_t>(label);
    auto* wait = memory + CommandWord;
    wait[0] = Pm4(7, ItWaitRegMem, 0);
    wait[1] = WaitMemoryEqual;
    wait[2] = static_cast<std::uint32_t>(address);
    wait[3] = static_cast<std::uint32_t>(address >> 32u);
    wait[4] = 1;
    wait[5] = 0xffffffffu;
    wait[6] = 10;
    AgcDriverSubmitGraphics_nid_postfix(wait, 7);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool parked = false;
    while (!parked && std::chrono::steady_clock::now() < deadline) {
        std::array<AgcDriver::AwaitedWait, 8> waits{};
        const auto count = AgcDriverAwaitedWaits_nid_postfix(waits.data(), waits.size());
        for (std::size_t i = 0; i < count && i < waits.size(); ++i) parked = parked || waits[i].address == address;
        if (!parked) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    Require(parked, "the GPU did not park on the label");
    Say(WaitParked);
    int closed = 0;
    EnumWindows(&CloseOwnWindow, reinterpret_cast<LPARAM>(&closed));
    Require(closed != 0, "the VideoOut window was not found");
    Say(WindowClosed);
    for (;;) Sleep(INFINITE);
}

struct ChildResult {
    bool ended = false;
    DWORD code = 0;
    std::string output;
};

ChildResult RunChild(const wchar_t* mode) {
    std::wstring self(MAX_PATH, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
    Require(!self.empty(), "cannot find the test executable");
    std::wstring directory(MAX_PATH, L'\0');
    directory.resize(GetTempPathW(static_cast<DWORD>(directory.size()), directory.data()));
    std::wstring log(MAX_PATH, L'\0');
    Require(GetTempFileNameW(directory.c_str(), L"kgx", 0, log.data()) != 0, "cannot name the child log");
    log.resize(wcslen(log.c_str()));
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE output = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    Require(output != INVALID_HANDLE_VALUE, "cannot open the child log");
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nullptr;
    startup.hStdOutput = output;
    startup.hStdError = output;
    std::wstring command = L"\"" + self + L"\" " + mode;
    Require(SetEnvironmentVariableW(L"APS5_TRACE_EXIT", L"1") != FALSE, "cannot set APS5_TRACE_EXIT for the child");
    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessW(self.c_str(), command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &process);
    CloseHandle(output);
    Require(created != FALSE, "cannot start the child");
    CloseHandle(process.hThread);
    ChildResult result;
    result.ended = WaitForSingleObject(process.hProcess, ChildTimeoutMs) == WAIT_OBJECT_0;
    if (!result.ended) {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 10000);
    }
    GetExitCodeProcess(process.hProcess, &result.code);
    CloseHandle(process.hProcess);
    std::ifstream file(std::filesystem::path(log), std::ios::binary);
    result.output.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    file.close();
    DeleteFileW(log.c_str());
    std::fwrite(result.output.data(), 1, result.output.size(), stdout);
    std::fflush(stdout);
    return result;
}

bool Contains(const std::string& text, std::string_view part) {
    return text.find(part) != std::string::npos;
}

int Verdict(const char* name, const ChildResult& child, const char* marker, DWORD expected, const char* after, const char* stop) {
    if (!Contains(child.output, Started)) {
        if (std::getenv("ANYPS5_REQUIRE_VULKAN") == nullptr && child.ended) {
            std::printf("%s: skipped, the Kyty GPU did not start (no usable Vulkan device)\n", name);
            return 77;
        }
        std::printf("%s: FAILED: the Kyty GPU did not start\n", name);
        return 1;
    }
    if (!Contains(child.output, marker)) {
        std::printf("%s: FAILED: the child stopped before %s\n", name, after);
        return 1;
    }
    if (!child.ended) {
        std::printf("%s: FAILED: the process was still running %lu s after %s\n", name, ChildTimeoutMs / 1000, after);
        return 1;
    }
    if (child.code != expected) {
        std::printf("%s: FAILED: the process ended with 0x%lx instead of %lu after %s\n", name, child.code, expected, after);
        return 1;
    }
    if (stop != nullptr && !Contains(child.output, stop)) {
        std::printf("%s: FAILED: the log lacks \"%s\"\n", name, stop);
        return 1;
    }
    if (Contains(child.output, ModuleTeardown)) {
        std::printf("%s: FAILED: the process ended through ExitProcess, which ran the static destructors of its modules after %s\n", name, after);
        return 1;
    }
    std::printf("%s: ok\n", name);
    return 0;
}

}

int main(int argc, char** argv) {
    const std::string_view mode = argc == 2 ? argv[1] : "";
    if (mode.starts_with("child-")) {
        try {
            if (mode == "child-exit") ChildExit();
            if (mode == "child-close") ChildClose();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "gpu-exit-shutdown: the child stopped: %s\n", error.what());
        }
        return 2;
    }
    try {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
        if (mode == "exit") return Verdict("kyty_shim_gpu_exit", RunChild(L"child-exit"), ExitQueued, KytyExitCode, "the Kyty EXIT on its GPU thread", "unknown custom code");
        if (mode == "close") return Verdict("kyty_shim_gpu_close", RunChild(L"child-close"), WindowClosed, 0, "the window close", nullptr);
        Require(false, "expected exit or close");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "gpu-exit-shutdown: FAILED: %s\n", error.what());
    }
    return 1;
}
