// Regression for the host-copy drain split: a callback that writes guest
// memory only waits for copies whose *source* overlaps that range, and an
// upload only waits for copies whose *destination* overlaps the host range it
// is about to overwrite; Drain()/Finish() boundaries still wait for every
// queued guest copy.

#include "graphics/host_gpu/renderer/hostCopyQueue.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <semaphore>
#include <thread>

namespace {

using namespace Libs::Graphics;

std::binary_semaphore* g_block_entered = nullptr;
std::binary_semaphore* g_block_release = nullptr;

void BlockWorker(void*, uint64_t, uint64_t) {
	g_block_entered->release();
	g_block_release->acquire();
}

int  g_failures = 0;
void Check(bool ok, const char* what, int line) {
	if (!ok) {
		std::printf("FAIL %s:%d %s\n", __FILE__, line, what);
		g_failures++;
	}
}
#define CHECK(condition) Check((condition), #condition, __LINE__)

// A blocking Call followed by a guest-source Copy. The worker stays blocked in
// the Call, so the copy (and its source range) stays outstanding until Release.
class BlockedCopy {
public:
	BlockedCopy() {
		g_block_entered = &entered;
		g_block_release = &release;
		queue.Call(BlockWorker, nullptr, 0, 0);
		queue.Copy(destination.data(), guest.data(), guest.size());
		queue.Flush();
	}

	std::array<uint8_t, 4096> guest {};
	std::array<uint8_t, 4096> destination {};
	std::binary_semaphore     entered {0};
	std::binary_semaphore     release {0};
	HostCopyQueue             queue;

	void WaitEntered() { entered.acquire(); }
	void Release() { release.release(); }
};

bool WaitReturnedWithin(std::binary_semaphore& release, HostCopyQueue& queue,
                        uint64_t begin, uint64_t end) {
	std::atomic<bool> done {false};
	std::thread       waiter([&] {
        queue.WaitForGuestWrites(begin, end);
        done.store(true, std::memory_order_release);
    });
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	const bool returned = done.load(std::memory_order_acquire);
	if (!returned) {
		release.release();
	}
	waiter.join();
	return returned;
}

bool WaitDestReturnedWithin(std::binary_semaphore& release, HostCopyQueue& queue,
                            uint64_t begin, uint64_t end) {
	std::atomic<bool> done {false};
	std::thread       waiter([&] {
        queue.WaitForDestinations(begin, end);
        done.store(true, std::memory_order_release);
    });
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	const bool returned = done.load(std::memory_order_acquire);
	if (!returned) {
		release.release();
	}
	waiter.join();
	return returned;
}

bool DrainReturnedWithin(std::binary_semaphore& release, HostCopyQueue& queue) {
	std::atomic<bool> done {false};
	std::thread       waiter([&] {
        queue.Drain();
        done.store(true, std::memory_order_release);
    });
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	const bool returned = done.load(std::memory_order_acquire);
	if (!returned) {
		release.release();
	}
	waiter.join();
	return returned;
}

} // namespace

extern "C" int RunKytyHostCopyDrainOrderTest() {
	{
		// The staging/stream destination of a queued copy is protected too:
		// reusing a disjoint range is free, reusing the copied range waits.
		BlockedCopy copies;
		copies.WaitEntered();
		const auto destination = reinterpret_cast<uint64_t>(copies.destination.data());
		CHECK(WaitDestReturnedWithin(copies.release, copies.queue, destination + copies.destination.size(),
		                             destination + copies.destination.size() + 64));
		CHECK(copies.queue.Completed() == 0);

		std::atomic<bool> destination_waited {false};
		std::thread       destination_waiter([&] {
            copies.queue.WaitForDestinations(destination + 16, destination + 48);
            destination_waited.store(true, std::memory_order_release);
        });
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		CHECK(!destination_waited.load(std::memory_order_acquire));
		copies.Release();
		destination_waiter.join();
		CHECK(destination_waited.load(std::memory_order_acquire));
		CHECK(copies.queue.Completed() == 2);
		CHECK(std::memcmp(copies.destination.data(), copies.guest.data(), copies.guest.size()) == 0);
	}

	{
		BlockedCopy copies;
		copies.WaitEntered();
		CHECK(copies.queue.Completed() == 0);

		// Disjoint source: no wait even though the copy is still queued.
		std::array<uint8_t, 64> disjoint {};
		CHECK(WaitReturnedWithin(copies.release, copies.queue,
		                         reinterpret_cast<uint64_t>(disjoint.data()),
		                         reinterpret_cast<uint64_t>(disjoint.data() + disjoint.size())));
		CHECK(copies.queue.Completed() == 0);

		// Adjacent end/start is not an overlap.
		const auto source = reinterpret_cast<uint64_t>(copies.guest.data());
		CHECK(WaitReturnedWithin(copies.release, copies.queue, source + copies.guest.size(),
		                         source + copies.guest.size() + 64));
		CHECK(copies.queue.Completed() == 0);

		// Zero-length write is not an overlap.
		CHECK(WaitReturnedWithin(copies.release, copies.queue, source, source));
		CHECK(copies.queue.Completed() == 0);

		// Touching the source range must wait until the copy completes.
		std::atomic<bool> overlapped {false};
		std::thread       waiter([&] {
            copies.queue.WaitForGuestWrites(source + 16, source + 48);
            overlapped.store(true, std::memory_order_release);
        });
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		CHECK(!overlapped.load(std::memory_order_acquire));
		copies.Release();
		waiter.join();
		CHECK(overlapped.load(std::memory_order_acquire));
		CHECK(copies.queue.Completed() == 2);
		CHECK(copies.queue.Published() == 2);
		CHECK(std::memcmp(copies.destination.data(), copies.guest.data(), copies.guest.size()) == 0);
	}

	{
		// Drain keeps the old full-queue behaviour at sync/readback boundaries.
		BlockedCopy copies;
		copies.WaitEntered();
		CHECK(!DrainReturnedWithin(copies.release, copies.queue));
		CHECK(copies.queue.Completed() == 2);
	}

	{
		// A range already completed by the worker does not wait again.
		std::array<uint8_t, 64> guest {};
		std::array<uint8_t, 64> destination {};
		HostCopyQueue           queue;
		queue.Copy(destination.data(), guest.data(), guest.size());
		queue.WaitForGuestWrites(reinterpret_cast<uint64_t>(guest.data()),
		                         reinterpret_cast<uint64_t>(guest.data() + guest.size()));
		CHECK(queue.Completed() == 1);
		CHECK(queue.Published() == 1);
		CHECK(std::memcmp(destination.data(), guest.data(), guest.size()) == 0);
	}

	if (g_failures != 0) {
		std::printf("kyty_shim_host_copy_drain: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("kyty_shim_host_copy_drain: ok\n");
	return 0;
}
