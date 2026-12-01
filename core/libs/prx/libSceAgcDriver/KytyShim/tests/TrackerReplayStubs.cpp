#include "TrackerReplay.hpp"

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/threads.h"
#include "common/virtualMemory.h"
#include "graphics/host_gpu/hotWriteWatch.h"
#include "graphics/host_gpu/memoryTracker.h"
#include "kernel/memory.h"

#include <cstdio>
#include <cstdlib>
#include <string>

extern "C" [[noreturn]] void LibcTerminate_nid_no_patch(int code) {
	std::_Exit(code);
}

namespace Log {

void Flush() {}

void WriteToConsoleAndLog(std::string_view) {}

void WriteToSessionLog(std::string_view text) {
	if (text.starts_with("PageManager fatal: ")) {
		Replay::OnFatal(text);
	}
}

}

namespace Common {

void DbgExitHandler(char const*, int, std::string_view text) {
	Replay::OnFatal(text);
}

void DbgExitIfHandler(char const* expr, char const*, int) {
	Replay::OnFatal(std::string("exit if ") + expr);
}

void DbgNotImplementedHandler(char const* expr, char const*, int) {
	Replay::OnFatal(std::string("not implemented ") + expr);
}

namespace Thread {

bool HasReservedCore() {
	return false;
}

}

}

namespace Libs::LibKernel::Memory {

bool ProtectGuestHostMemory(uint64_t, uint64_t, Common::VirtualMemory::Mode) {
	return Replay::ProtectAnswer();
}

}

namespace Libs::Graphics {

#if defined(ANYPS5_KYTY) && defined(_WIN32) && (!defined(__clang__) || defined(ANYPS5_KYTY_DLL))
thread_local std::vector<MemoryTracker::DeferredProtect> MemoryTracker::s_deferred;
#endif

HotWriteWatch::HotWriteWatch() noexcept {
	if (Replay::HotAvailable()) {
		m_uffd    = 1;
		m_pagemap = 1;
	}
}

HotWriteWatch::~HotWriteWatch() = default;

HotWriteWatch& HotWriteWatch::Get() noexcept {
	static HotWriteWatch watch;
	return watch;
}

bool HotWriteWatch::Watch(uint64_t begin, uint64_t end) const noexcept {
	return Replay::HotWatch(begin, end);
}

void HotWriteWatch::Unwatch(uint64_t begin, uint64_t end) const noexcept {
	Replay::HotUnwatch(begin, end);
}

bool HotWriteWatch::Collect(uint64_t begin, uint64_t end, Written written, void* context, bool strict) const noexcept {
	return Replay::HotCollect(begin, end, written, context, strict);
}

}
