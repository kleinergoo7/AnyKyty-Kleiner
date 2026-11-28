#include "graphics/host_gpu/renderer/pipeline/foregroundCompile.h"
#include "prx/libc/include/Shutdown.hpp"
#include "prx/libkernel/Time/include/Time.hpp"
#include "prx/libkernel/include/Api.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <unistd.h>

namespace {

Libs::Graphics::ForegroundCompile compiler;
std::atomic<bool> waitReturned{false};
std::atomic<bool> releaseWorker{false};
std::atomic<bool> workerFinished{false};
int guestSignal = 0;

void APS5_VABI GuestHandlerCalled(int signal) {
    guestSignal = signal;
}

void CheckShutdown() {
    waitReturned.wait(false);
    if (workerFinished.load()) std::_Exit(2);
    releaseWorker.store(true);
    releaseWorker.notify_one();
    compiler.Join();
    if (!workerFinished.load()) std::_Exit(3);
    std::puts("compile wait cancelled before worker completion");
}

}

int main() {
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &blocked, nullptr) != 0) return 1;
    KernelEnableHostTermination_nid_no_patch();
    signal_nid_postfix(SIGTERM, GuestHandlerCalled);
    if (raise_nid_postfix(SIGTERM) != 0 || guestSignal != SIGTERM) return 4;
    LibcRegisterShutdown_nid_postfix(CheckShutdown);
    std::stop_callback cancel(LibcShutdownToken_nid_postfix(), [] { compiler.Cancel(); });
    KernelPauseGuestClock_nid_no_patch();
    const auto started = std::chrono::steady_clock::now();
    const bool finished = compiler.Run([] {
        if (kill(getpid(), SIGTERM) != 0) std::_Exit(5);
        releaseWorker.wait(false);
        workerFinished.store(true);
    });
    KernelResumeGuestClock_nid_no_patch();
    if (finished || std::chrono::steady_clock::now() - started > std::chrono::seconds(2)) return 6;
    waitReturned.store(true);
    waitReturned.notify_one();
    LibcAwaitExit_nid_postfix();
}
