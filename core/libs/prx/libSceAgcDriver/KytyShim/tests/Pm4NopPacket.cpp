#include "TestVulkanDevice.h"
#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/pm4.h"
#include "prx/libc/include/GuestArena.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

using namespace Libs::Graphics;
constexpr const char* Name = "kyty_shim_pm4_nop";
constexpr uint32_t Guard = 0xfeedcafeu;

static_assert(Pm4::PacketSizeDw(0x00000000u) == 1u);
static_assert(Pm4::PacketSizeDw(0x00050000u) == 6u);
static_assert(Pm4::PacketSizeDw(0x3fff1000u) == 1u);
static_assert(Pm4::PacketSizeDw(0xc0032400u) == 5u);
static_assert(Pm4::IsType0Nop(0x00000000u));
static_assert(Pm4::IsType0Nop(0x00000001u));
static_assert(Pm4::IsType0Nop(0x00000100u));
static_assert(Pm4::IsType0Nop(0x3fff1000u));
static_assert(!Pm4::IsType0Nop(0x00050000u));
static_assert(!Pm4::IsType0(0xc0032400u));

void Require(bool value, const char* message) {
	if (!value) throw std::runtime_error(message);
}

std::vector<uint32_t> WriteData(uint64_t address, uint32_t value) {
	std::vector<uint32_t> packet {0xc0033700u, 0x100u, static_cast<uint32_t>(address),
	                              static_cast<uint32_t>(address >> 32u), value};
	return packet;
}

void Append(std::vector<uint32_t>& stream, const std::vector<uint32_t>& packet) {
	stream.insert(stream.end(), packet.begin(), packet.end());
}

void Run(CommandProcessor& cp, std::span<const uint32_t> stream) {
	const Common::SoftExitScope soft;
	Pm4Execution execution;
	Require(cp.Process(execution, stream) == Pm4ProcessResult::Complete && execution.MadeProgress(),
	        "the complete PM4 stream was not consumed");
}

void CheckNopPayloadIsNotExecuted(CommandProcessor& cp, uint32_t* guest) {
	std::fill_n(guest, 8, Guard);

	const uint64_t fake = reinterpret_cast<uint64_t>(guest + 2);
	std::vector<uint32_t> stream;
	Append(stream, WriteData(reinterpret_cast<uint64_t>(guest + 1), 0x11223344u));
	stream.push_back(0x00000000u);
	stream.push_back(0x00000001u);
	stream.push_back(0x00000100u);
	stream.push_back(0x3fff1000u);
	stream.insert(stream.end(), {0xc0041000u, 0xc0033700u, 0x100u, static_cast<uint32_t>(fake),
	                             static_cast<uint32_t>(fake >> 32u), 0xdeadbeefu});
	Append(stream, WriteData(reinterpret_cast<uint64_t>(guest + 3), 0x55667788u));
	stream.insert(stream.end(), 8, 0u);
	Append(stream, WriteData(reinterpret_cast<uint64_t>(guest + 4), 0xaabbccddu));

	Run(cp, stream);
	Require(guest[0] == Guard && guest[1] == 0x11223344u, "the write before the NOP changed");
	Require(guest[2] == Guard, "the NOP payload was executed as a packet");
	Require(guest[3] == 0x55667788u, "the write after the NOP changed");
	Require(guest[4] == 0xaabbccddu, "the write after the zero padding changed");
	Require(guest[5] == Guard && guest[6] == Guard && guest[7] == Guard, "the NOP wrote a guard word");
}

void CheckZeroFilledBuffer(CommandProcessor& cp) {
	const std::vector<uint32_t> stream(2700, 0u);
	Run(cp, stream);
}

void CheckType0RegisterWriteIsRejected(CommandProcessor& cp) {
	const std::vector<uint32_t> stream {0x00010000u, 0x12345678u};
	bool rejected = false;
	try {
		const Common::SoftExitScope soft;
		Pm4Execution execution;
		(void)cp.Process(execution, stream);
	} catch (const Common::SoftExitError& error) {
		rejected = std::string_view(error.what()).find("type-0 register write") != std::string_view::npos;
	}
	Require(rejected, "a type-0 register write was not rejected");
}

}

extern "C" int RunKytyPm4NopTest() {
	Common::InitializeThreads();
	Config::Initialize();
	Config::Load(Config::ConfigOptions {});
	KytyShimTests::TestVulkanDevice gpu;
	if (const auto* unavailable = gpu.Initialize(false, true)) {
		const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
		std::fprintf(stderr, "%s: %s, no usable Vulkan device (%s)\n", Name,
		             required ? "FAILED" : "skipped", unavailable);
		return required ? 1 : 77;
	}
	if (!gpu.graphics.CreateAllocator()) {
		std::fprintf(stderr, "%s: FAILED: could not create the allocator\n", Name);
		return 1;
	}
	constexpr size_t Bytes = 0x10000;
	auto* guest = static_cast<uint32_t*>(GuestArena::GuestArenaAllocate_nid_postfix(Bytes, Bytes));
	if (guest == nullptr) return 1;
	GuestArena::GuestArenaCommit_nid_postfix(guest, Bytes, 0x04, Bytes);
	int result = 0;
	try {
		RenderContext renderer(gpu.graphics);
		CommandProcessor cp(renderer, 0);
		cp.Reset();
		cp.BufferInit();
		CheckNopPayloadIsNotExecuted(cp, guest);
		CheckZeroFilledBuffer(cp);
		CheckType0RegisterWriteIsRejected(cp);
		std::printf("%s: ok (%s)\n", Name, gpu.graphics.physical_device_properties.deviceName.data());
	} catch (const std::exception& error) {
		std::fprintf(stderr, "%s: FAILED: %s\n", Name, error.what());
		result = 1;
	}
	GuestArena::GuestArenaReset_nid_postfix(guest, Bytes);
	GuestArena::GuestArenaRelease_nid_postfix(guest, Bytes);
	return result;
}
