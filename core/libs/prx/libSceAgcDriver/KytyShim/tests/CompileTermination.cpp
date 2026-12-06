#include "graphics/host_gpu/renderer/pipeline/foregroundCompile.h"
#include "prx/libc/include/Shutdown.hpp"
#include "prx/libkernel/Time/include/Time.hpp"
#include "prx/libkernel/include/Api.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;
using Compile = Libs::Graphics::ForegroundCompile<int>;

constexpr const char* Name = "kyty_shim_compile_termination";

[[noreturn]] void Fail(const char* what) {
    std::fprintf(stderr, "%s: FAILED: %s\n", Name, what);
    std::fflush(stderr);
    std::_Exit(1);
}

void Check(bool condition, const char* what) {
    if (!condition) Fail(what);
}

struct Rendezvous {
    std::mutex mutex;
    std::condition_variable changed;
    int arrived = 0;

    bool Meet(int count) {
        std::unique_lock lock(mutex);
        arrived++;
        changed.notify_all();
        return changed.wait_for(lock, 2s, [&] { return arrived >= count; });
    }
};

int Parallel() {
    Compile compile;
    Rendezvous meeting;
    std::optional<int> first;
    std::optional<int> second;
    std::thread graphics([&] { first = compile.Run([&] { return meeting.Meet(2) ? 1 : -1; }); });
    std::thread compute([&] { second = compile.Run([&] { return meeting.Meet(2) ? 2 : -2; }); });
    graphics.join();
    compute.join();
    Check(first == 1 && second == 2, "two blocking compiles did not run at the same time");
    Check(compile.Workers() == 2, "two simultaneous compiles did not get a worker each");
    Check(compile.Run([] { return 3; }) == 3, "a later compile did not run");
    Check(compile.Workers() == 2, "a later compile did not reuse an idle worker");
    bool thrown = false;
    try {
        (void)compile.Run([]() -> int { throw std::runtime_error("driver"); });
    } catch (const std::runtime_error&) {
        thrown = true;
    }
    Check(thrown, "a failed compile did not reach its caller");
    return 0;
}

int Cancel() {
    Compile compile;
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool released = false;
    std::optional<int> result {0};
    std::thread caller([&] {
        result = compile.Run([&] {
            std::unique_lock lock(mutex);
            entered = true;
            changed.notify_all();
            changed.wait(lock, [&] { return released; });
            return 7;
        });
    });
    {
        std::unique_lock lock(mutex);
        Check(changed.wait_for(lock, 2s, [&] { return entered; }), "the compile did not start");
    }
    const auto cancelled = std::chrono::steady_clock::now();
    compile.Cancel();
    caller.join();
    Check(std::chrono::steady_clock::now() - cancelled < 1s, "the cancelled caller waited for the compile");
    Check(!result, "the cancelled caller received a result");
    Check(!compile.Run([] { return 8; }), "a compile started after the cancellation");
    Check(!compile.JoinUntil(std::chrono::steady_clock::now() + 100ms),
          "JoinUntil returned true while an abandoned compile was still running");
    {
        std::lock_guard lock(mutex);
        released = true;
    }
    changed.notify_all();
    Check(compile.JoinUntil(std::chrono::steady_clock::now() + 2s),
          "JoinUntil returned false after the abandoned compile finished");
    compile.Join();
    const auto abandoned = compile.TakeAbandoned();
    Check(abandoned.size() == 1 && abandoned.front() == 7, "the abandoned result was not kept for destruction");
    return 0;
}

Compile terminated;
std::atomic<bool> waitReturned {false};
std::atomic<bool> releaseWorker {false};
std::atomic<bool> workerFinished {false};
int guestSignal = 0;

void APS5_VABI GuestHandlerCalled(int signal) {
    guestSignal = signal;
}

void CheckShutdown() {
    waitReturned.wait(false);
    if (workerFinished.load()) Fail("the wait returned only once the compile had finished");
    releaseWorker.store(true);
    releaseWorker.notify_one();
    terminated.Join();
    Check(workerFinished.load(), "the abandoned compile did not finish");
    Check(terminated.TakeAbandoned().size() == 1, "the abandoned compile left no result");
    std::puts("compile wait cancelled before worker completion");
    std::fflush(stdout);
}

int Sigterm() {
    KernelEnableHostTermination_nid_no_patch();
    signal_nid_postfix(SIGTERM, GuestHandlerCalled);
    if (raise_nid_postfix(SIGTERM) != 0 || guestSignal != SIGTERM) Fail("a guest SIGTERM did not reach the guest handler");
    LibcRegisterShutdown_nid_postfix(CheckShutdown);
    std::stop_callback cancel(LibcShutdownToken_nid_postfix(), [] { terminated.Cancel(); });
    KernelPauseGuestClock_nid_no_patch();
    const auto started = std::chrono::steady_clock::now();
    const auto finished = terminated.Run([] {
        if (kill(getpid(), SIGTERM) != 0) Fail("kill");
        releaseWorker.wait(false);
        workerFinished.store(true);
        return 1;
    });
    KernelResumeGuestClock_nid_no_patch();
    Check(!finished && std::chrono::steady_clock::now() - started < 2s, "SIGTERM did not end the compile wait");
    waitReturned.store(true);
    waitReturned.notify_one();
    LibcAwaitExit_nid_postfix();
}

std::atomic<bool> stuck {false};

void HangShutdown() {
    stuck.store(true);
    stuck.notify_all();
    for (;;) pause();
}

int SecondSigterm() {
    KernelEnableHostTermination_nid_no_patch();
    LibcRegisterShutdown_nid_postfix(HangShutdown);
    if (kill(getpid(), SIGTERM) != 0) Fail("kill");
    stuck.wait(false);
    if (kill(getpid(), SIGTERM) != 0) Fail("kill");
    for (;;) pause();
}

bool Child(const char* scenario, int (*run)(), int signal) {
    std::fflush(nullptr);
    const pid_t child = fork();
    if (child < 0) Fail("fork");
    if (child == 0) std::_Exit(run());
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    int status = 0;
    for (;;) {
        const pid_t done = waitpid(child, &status, WNOHANG);
        if (done == child) break;
        if (done < 0) Fail("waitpid");
        if (std::chrono::steady_clock::now() > deadline) {
            kill(child, SIGKILL);
            waitpid(child, &status, 0);
            std::fprintf(stderr, "%s: FAILED: %s did not end within 4 s\n", Name, scenario);
            return false;
        }
        std::this_thread::sleep_for(5ms);
    }
    const bool passed = signal == 0 ? WIFEXITED(status) && WEXITSTATUS(status) == 0
                                    : WIFSIGNALED(status) && WTERMSIG(status) == signal;
    if (!passed) {
        std::fprintf(stderr, "%s: FAILED: %s ended with status 0x%x\n", Name, scenario, status);
        return false;
    }
    std::printf("%s: %s passed\n", Name, scenario);
    return true;
}

}

int main() {
#ifdef KYTY_COMPILE_HOST_ONLY
    // Host-only scenario: linking libc.prx here would make its guest
    // personality/__cxa_* exports interpose the host C++ runtime, and a
    // throw in a non-main thread would terminate instead of reaching the
    // catch. This executable validates the host compile path without the
    // guest runtime loaded.
    const bool passed = Child("parallel compiles", Parallel, 0);
#else
    bool passed = Child("cancellation", Cancel, 0);
    passed = Child("SIGTERM during a compile", Sigterm, 0) && passed;
    passed = Child("second SIGTERM while the shutdown hangs", SecondSigterm, SIGTERM) && passed;
#endif
    if (!passed) return 1;
    std::printf("%s: ok\n", Name);
    return 0;
}
