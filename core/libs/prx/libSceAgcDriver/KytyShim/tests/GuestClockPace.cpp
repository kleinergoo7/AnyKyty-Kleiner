#include "prx/libkernel/Time/include/Time.hpp"
#include "prx/libkernel/include/Api.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {

using namespace std::chrono_literals;

void Check(bool condition, const char* message) {
	if (condition) {
		return;
	}
	std::fprintf(stderr, "kyty_shim_guest_clock_pace: FAILED: %s\n", message);
	std::abort();
}

std::uint64_t ClockNanos(int clockId) {
	KernelTimespec ts {};
	Check(clock_gettime_nid_postfix(clockId, &ts) == 0, "clock_gettime failed");
	return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
}

std::uint64_t TimeOfDayMicros() {
	KernelTimeval tv {};
	Check(gettimeofday_nid_postfix(&tv, nullptr) == 0, "gettimeofday failed");
	return static_cast<std::uint64_t>(tv.tv_sec) * 1000000ULL + static_cast<std::uint64_t>(tv.tv_usec);
}

bool AlwaysBusy(void*) {
	return true;
}

bool AlwaysIdle(void*) {
	return false;
}

void TestBeforeFirstFlipIsUnpaced() {
	KernelResetGuestFramePace_nid_no_patch();
	KernelSetGuestGpuBusyCallback_nid_no_patch(&AlwaysBusy, nullptr);
	const auto t0 = sceKernelGetProcessTime();
	std::this_thread::sleep_for(40ms);
	const auto t1 = sceKernelGetProcessTime();
	Check(!KernelGuestClockPaused_nid_no_patch(), "clock held before first flip");
	Check(t1 - t0 >= 25000, "clock did not advance before first flip");
	KernelSetGuestGpuBusyCallback_nid_no_patch(nullptr, nullptr);
}

void TestCapsAllClocksToOneConsoleFrameWhenBusy() {
	KernelResetGuestFramePace_nid_no_patch();
	KernelSetGuestGpuBusyCallback_nid_no_patch(&AlwaysBusy, nullptr);
	KernelSetGuestFramePeriodNanos_nid_no_patch(20000000ULL);
	KernelNoteGuestFlip_nid_no_patch();
	const auto proc0 = sceKernelGetProcessTime();
	const auto mono0 = ClockNanos(4);
	const auto real0 = ClockNanos(0);
	const auto tod0  = TimeOfDayMicros();
	const auto tsc0  = sceKernelReadTsc();
	const auto freq  = sceKernelGetTscFrequency();

	std::this_thread::sleep_for(120ms);

	Check(KernelGuestClockPaused_nid_no_patch(), "clock did not hold past frame budget");
	const auto proc1 = sceKernelGetProcessTime();
	const auto mono1 = ClockNanos(4);
	const auto real1 = ClockNanos(0);
	const auto tod1  = TimeOfDayMicros();
	const auto tsc1  = sceKernelReadTsc();

	const auto procDeltaUs = proc1 - proc0;
	const auto monoDeltaUs = (mono1 - mono0) / 1000ULL;
	const auto realDeltaUs = real1 > real0 ? (real1 - real0) / 1000ULL : 0ULL;
	const auto todDeltaUs  = tod1 > tod0 ? tod1 - tod0 : 0ULL;
	const auto tscDeltaUs  = (tsc1 - tsc0) * 1000000ULL / freq;

	Check(procDeltaUs >= 15000 && procDeltaUs <= 35000, "process time not capped to frame budget");
	Check(monoDeltaUs >= 15000 && monoDeltaUs <= 35000, "CLOCK_MONOTONIC not capped to frame budget");
	Check(realDeltaUs <= 35000, "CLOCK_REALTIME not capped to frame budget");
	Check(todDeltaUs <= 35000, "gettimeofday not capped to frame budget");
	Check(tscDeltaUs >= 15000 && tscDeltaUs <= 35000, "TSC not capped to frame budget");

	const auto sleepStart = std::chrono::steady_clock::now();
	Check(sceKernelUsleep_nid_postfix(5000) == 0, "sceKernelUsleep failed while held");
	const auto sleepElapsed = std::chrono::steady_clock::now() - sleepStart;
	Check(sleepElapsed < 80ms, "sceKernelUsleep blocked on frame-paced clock");

	KernelNoteGuestFlip_nid_no_patch();
	Check(!KernelGuestClockPaused_nid_no_patch(), "flip did not release held clock");
	const auto procAfterFlip = sceKernelGetProcessTime();
	const auto tscAfterFlip  = sceKernelReadTsc();
	Check(procAfterFlip >= proc1 && procAfterFlip - proc1 < 10000, "process time jumped across flip");
	Check(tscAfterFlip >= tsc1, "TSC went backwards across flip");

	std::this_thread::sleep_for(60ms);
	const auto proc2 = sceKernelGetProcessTime();
	Check(proc2 - proc1 >= 15000 && proc2 - proc1 <= 35000, "second frame did not advance by one frame budget");

	KernelSetGuestGpuBusyCallback_nid_no_patch(nullptr, nullptr);
	KernelResetGuestFramePace_nid_no_patch();
}

void TestCapsPureCpuSlowFrameAndReleasesIdleLimiter() {
	KernelResetGuestFramePace_nid_no_patch();
	KernelSetGuestGpuBusyCallback_nid_no_patch(&AlwaysIdle, nullptr);
	KernelSetGuestFramePeriodNanos_nid_no_patch(20000000ULL);
	KernelNoteGuestFlip_nid_no_patch();

	const auto proc0 = sceKernelGetProcessTime();
	std::this_thread::sleep_for(90ms);
	const auto procHeld = sceKernelGetProcessTime();
	Check(procHeld - proc0 <= 35000, "pure CPU slow frame leaked wall time");

	const auto startTsc = sceKernelReadTsc();
	const auto targetTicks = sceKernelGetTscFrequency() * 40ULL / 1000ULL;
	const auto deadline = std::chrono::steady_clock::now() + 2s;
	while (sceKernelReadTsc() - startTsc < targetTicks) {
		Check(std::chrono::steady_clock::now() < deadline, "idle frame limiter deadlocked on held clock");
		Check(sceKernelUsleep_nid_postfix(2000) == 0, "sceKernelUsleep failed in limiter loop");
	}

	KernelSetGuestGpuBusyCallback_nid_no_patch(nullptr, nullptr);
	KernelResetGuestFramePace_nid_no_patch();
}

}

int main() {
	TestBeforeFirstFlipIsUnpaced();
	TestCapsAllClocksToOneConsoleFrameWhenBusy();
	TestCapsPureCpuSlowFrameAndReleasesIdleLimiter();
	std::printf("kyty_shim_guest_clock_pace: ok\n");
	return 0;
}
