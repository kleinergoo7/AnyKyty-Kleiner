#include "prx/libkernel/KernelErrors.hpp"
#include "prx/libkernel/include/Api.hpp"
#include "prx/libkernel/Pthread/include/Cond.hpp"
#include "prx/libkernel/Pthread/include/Mutex.hpp"
#include "prx/libkernel/Time/include/Time.hpp"
#include "prx/libkernel/Time/include/TimedWait.hpp"
#include "SceTypes.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <thread>

static void Require(bool value) { if (!value) std::abort(); }

static std::uint64_t MonotonicNanos() {
    KernelTimespec time{};
    Require(clock_gettime_nid_postfix(4, &time) == 0);
    return static_cast<std::uint64_t>(time.tv_sec) * 1000000000ULL + static_cast<std::uint64_t>(time.tv_nsec);
}

static void PausedTimeIsNotCounted() {
    const auto before = sceKernelGetProcessTime();
    KernelPauseGuestClock_nid_no_patch();
    KernelPauseGuestClock_nid_no_patch();
    const auto paused = sceKernelGetProcessTime();
    const auto pausedNanos = MonotonicNanos();
    Require(paused >= before);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    KernelResumeGuestClock_nid_no_patch();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    Require(sceKernelGetProcessTime() == paused);
    Require(MonotonicNanos() == pausedNanos);
    KernelResumeGuestClock_nid_no_patch();
    const auto resumed = sceKernelGetProcessTime();
    Require(resumed >= paused && resumed - paused < 30000);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    Require(sceKernelGetProcessTime() - resumed >= 15000);
    KernelResumeGuestClock_nid_no_patch();
    const auto unbalanced = sceKernelGetProcessTime();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    Require(sceKernelGetProcessTime() > unbalanced);
}

static void ClockStaysMonotonicWhileToggled() {
    std::atomic<bool> stop{false};
    std::atomic<bool> backwards{false};
    std::thread reader([&] {
        auto last = MonotonicNanos();
        while (!stop.load()) {
            const auto now = MonotonicNanos();
            if (now < last) backwards.store(true);
            last = now;
        }
    });
    for (unsigned i = 0; i < 2000; ++i) {
        KernelPauseGuestClock_nid_no_patch();
        std::this_thread::yield();
        KernelResumeGuestClock_nid_no_patch();
    }
    stop.store(true);
    reader.join();
    Require(!backwards.load());
}

struct TimedConditionContext {
    PthreadMutex mutex = nullptr;
    PthreadCond cond = nullptr;
    std::atomic<bool> entered{false};
    std::atomic<bool> finished{false};
    int result = 0;
    std::uint64_t guestElapsed = 0;
};

static void* APS5_VABI TimedConditionWaiter(void* arg) {
    auto& context = *static_cast<TimedConditionContext*>(arg);
    Require(scePthreadMutexLock(&context.mutex) == 0);
    const auto start = TimedWait::ClockNanos();
    context.entered.store(true, std::memory_order_release);
    context.result = scePthreadCondTimedwait(&context.cond, &context.mutex, 300000);
    context.guestElapsed = TimedWait::ClockNanos() - start;
    Require(scePthreadMutexUnlock(&context.mutex) == 0);
    context.finished.store(true, std::memory_order_release);
    return nullptr;
}

static void TimedConditionExcludesPausedTime() {
    TimedConditionContext context;
    Require(scePthreadMutexInit(&context.mutex, nullptr, nullptr) == 0);
    Require(scePthreadCondInit(&context.cond, nullptr, nullptr) == 0);
    Pthread thread = nullptr;
    Require(scePthreadCreate(&thread, nullptr, TimedConditionWaiter, &context, nullptr) == 0);

    const auto entryDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!context.entered.load(std::memory_order_acquire)) {
        Require(std::chrono::steady_clock::now() < entryDeadline);
        std::this_thread::yield();
    }

    const auto lockDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (;;) {
        const int result = scePthreadMutexTrylock(&context.mutex);
        if (result == 0) break;
        Require(result == SCE_KERNEL_ERROR_EBUSY);
        Require(std::chrono::steady_clock::now() < lockDeadline);
        std::this_thread::yield();
    }
    Require(!context.finished.load(std::memory_order_acquire));
    KernelPauseGuestClock_nid_no_patch();
    Require(scePthreadMutexUnlock(&context.mutex) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    Require(!context.finished.load(std::memory_order_acquire));
    KernelResumeGuestClock_nid_no_patch();

    const auto finishDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!context.finished.load(std::memory_order_acquire)) {
        Require(std::chrono::steady_clock::now() < finishDeadline);
        std::this_thread::yield();
    }
    Require(scePthreadJoin(thread, nullptr) == 0);
    Require(context.result == SCE_KERNEL_ERROR_ETIMEDOUT);
    Require(context.guestElapsed >= 300000000ULL);
    Require(scePthreadCondDestroy(&context.cond) == 0);
    Require(scePthreadMutexDestroy(&context.mutex) == 0);
}

int main() {
    PausedTimeIsNotCounted();
    ClockStaysMonotonicWhileToggled();
    TimedConditionExcludesPausedTime();
    return 0;
}
