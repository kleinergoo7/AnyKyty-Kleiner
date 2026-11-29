#include "common/frameProfile.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

namespace {

namespace Profile = Common::FrameProfile;
using Profile::Counter;
using Profile::Scope;
using Profile::Stage;

constexpr const char* Name = "kyty_shim_frame_profile";

void Spin(std::chrono::microseconds span) {
	const auto until = std::chrono::steady_clock::now() + span;
	while (std::chrono::steady_clock::now() < until) {
	}
}

void Dispatch(std::chrono::microseconds tables) {
	const Profile::Operation dispatch(Stage::Dispatch, Profile::OpKind::Dispatch);
	Profile::Count(Counter::Dispatches);
	Profile::NoteShader(0x1234);
	{
		const Scope lookup(Stage::PipelineLookup);
		Spin(std::chrono::microseconds(100));
	}
	{
		const Scope prepare(Stage::PrepareBindings);
		const Scope table(Stage::Tables);
		Profile::Count(Counter::TableSlotsResolved, 100);
		Spin(tables);
	}
	{
		const Scope commit(Stage::Commit);
		const Scope writes(Stage::DescriptorWrites);
		Profile::Count(Counter::DescriptorsWritten, 5);
		Spin(std::chrono::microseconds(200));
	}
}

}

int main(int argc, char** argv) {
	if (argc != 2) {
		std::fprintf(stderr, "usage: %s <directory>\n", argv[0]);
		return 2;
	}
	{
		const Scope before(Stage::Tables);
	}
	if (Profile::On()) {
		std::fprintf(stderr, "%s: FAILED: the profile is on before it starts\n", Name);
		return 1;
	}
	if (!Profile::Start(argv[1], 0, 300)) {
		std::fprintf(stderr, "%s: FAILED: cannot start the profile in %s\n", Name, argv[1]);
		return 1;
	}
	Profile::NameThread("Thread_GpuExecute");
	std::atomic<bool> stop {false};
	std::thread       record([&stop] {
        Profile::NameThread("Thread_GpuRecord");
        while (!stop.load(std::memory_order_relaxed)) {
            {
                const Scope wait(Stage::Wait);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const Scope replay(Stage::Replay);
            const Scope submit(Stage::Submit);
            Profile::Count(Counter::Submits);
            Spin(std::chrono::microseconds(200));
        }
    });
	for (int frame = 0; frame < 10; ++frame) {
		Profile::Count(Counter::GuestSubmits);
		if (frame == 0) {
			Profile::Event(Profile::EventKind::Stall, Profile::OpKind::Dispatch, 0x55, 0x66, 12.5,
			               "compute-wait generic-unbound:cs");
			for (int skip = 0; skip < 2; ++skip) {
				Profile::Event(Profile::EventKind::Skip, Profile::OpKind::Draw, 0x77, 0, 0, "NoPipeline");
			}
		}
		for (int dispatch = 0; dispatch < 4; ++dispatch) Dispatch(std::chrono::microseconds(1000));
		{
			const Scope idle(Stage::Idle);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		Profile::EndFrame(-1);
	}
	Dispatch(std::chrono::microseconds(1100000));
	Profile::EndFrame(-1);
	stop.store(true, std::memory_order_relaxed);
	record.join();
	Profile::Stop();
	std::printf("%s: ok %s\n", Name, argv[1]);
	return 0;
}
