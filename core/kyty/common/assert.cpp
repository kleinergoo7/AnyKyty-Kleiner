#include "common/assert.h"

#include "common/subsystems.h"
#include "kytyGitVersion.h"

#include <cstdio>
#include <cstdlib>
#include <fmt/format.h>
#include <string>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h>
#endif

namespace Common {

void TerminateWithoutTeardown(int code) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (const HMODULE libc = GetModuleHandleW(L"libc.prx"); libc != nullptr) {
		if (const auto terminate = reinterpret_cast<void (*)(int)>(
		        reinterpret_cast<void*>(GetProcAddress(libc, "LibcTerminate_nid_no_patch")));
		    terminate != nullptr) {
			terminate(code);
		}
	}
	TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
#endif
	std::_Exit(code);
}

static thread_local bool t_soft_exit = false;

SoftExitScope::SoftExitScope(): m_previous(t_soft_exit) {
	t_soft_exit = true;
}

SoftExitScope::~SoftExitScope() {
	t_soft_exit = m_previous;
}

static void ThrowIfSoft([[maybe_unused]] const std::string& text) {
#if defined(__cpp_exceptions)
	if (t_soft_exit) {
		throw SoftExitError(text);
	}
#endif
}

[[noreturn]] static void DbgReport(const char* title, std::string_view text, const char* file,
                                   int line) {
	Log::WriteToConsoleAndLog(fmt::format("--- Build ---\n{}\n{}\n{} in {}:{}\n", KYTY_BUILD_LABEL,
	                                      title, text, file, line));
	Subsystems::EmergencyShutdownActive();
	std::fflush(nullptr);
	TerminateWithoutTeardown(321);
}

void DbgExitIfHandler(const char* expr, const char* file, int line) {
	ThrowIfSoft(fmt::format("condition ({}) is true at {}:{}", expr, file, line));
	DbgReport("--- Fatal Error ---", fmt::format("Error: condition ({}) is true", expr), file,
	          line);
}

void DbgNotImplementedHandler(const char* expr, const char* file, int line) {
	ThrowIfSoft(fmt::format("not implemented ({}) at {}:{}", expr, file, line));
	DbgReport("--- Fatal Error ---", fmt::format("Not implemented ({})", expr), file, line);
}

void DbgExitHandler(const char* file, int line, std::string_view text) {
	ThrowIfSoft(fmt::format("{} at {}:{}", text, file, line));
	DbgReport("--- Error ---", text, file, line);
}

}
