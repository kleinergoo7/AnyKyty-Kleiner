#include "common/assert.h"
#include "common/logging/log.h"
#include "prx/libc/include/Shutdown.hpp"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>

extern "C" int KytyFatalExitModuleLoaded();

namespace Log {

void Flush() {}

void WriteToConsoleAndLog(std::string_view text) {
	std::fwrite(text.data(), 1, text.size(), stderr);
	std::fflush(stderr);
}

void WriteToSessionLog(std::string_view) {}

}

namespace {

constexpr DWORD ChildTimeoutMs = 15000;
constexpr DWORD FatalExitCode  = 321;

int Fail(const char* reason) {
	std::printf("kyty_shim_fatal_exit: FAILED %s\n", reason);
	return 1;
}

void ExitDrain() {
	const char text[] = "kyty_shim_fatal_exit: libc exit drain ran\n";
	DWORD      written = 0;
	WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, sizeof(text) - 1, &written, nullptr);
}

int Child() {
	KytyFatalExitModuleLoaded();
	LibcSetExitDrain_nid_no_patch(&ExitDrain);
	std::thread worker([] {
		Common::DbgExitHandler(__FILE__, __LINE__, "kyty_shim_fatal_exit: forced fatal exit");
	});
	worker.join();
	return 0;
}

int Parent() {
	char self[MAX_PATH] = "";
	if (GetModuleFileNameA(nullptr, self, MAX_PATH) == 0) return Fail("GetModuleFileNameA");
	SECURITY_ATTRIBUTES attributes {sizeof(attributes), nullptr, TRUE};
	HANDLE              read  = nullptr;
	HANDLE              write = nullptr;
	if (!CreatePipe(&read, &write, &attributes, 0)) return Fail("CreatePipe");
	SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
	STARTUPINFOA startup {};
	startup.cb         = sizeof(startup);
	startup.dwFlags    = STARTF_USESTDHANDLES;
	startup.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
	startup.hStdOutput = write;
	startup.hStdError  = write;
	std::string         command = std::string("\"") + self + "\" child";
	PROCESS_INFORMATION process {};
	if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup,
	                    &process)) {
		return Fail("CreateProcessA");
	}
	CloseHandle(write);
	std::string output;
	std::thread reader([&] {
		char  buffer[4096];
		DWORD count = 0;
		while (ReadFile(read, buffer, sizeof(buffer), &count, nullptr) && count != 0) {
			output.append(buffer, count);
		}
	});
	const bool exited = WaitForSingleObject(process.hProcess, ChildTimeoutMs) == WAIT_OBJECT_0;
	if (!exited) {
		TerminateProcess(process.hProcess, 1);
		WaitForSingleObject(process.hProcess, INFINITE);
	}
	reader.join();
	DWORD code = 0;
	GetExitCodeProcess(process.hProcess, &code);
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	CloseHandle(read);
	std::fwrite(output.data(), 1, output.size(), stdout);
	if (!exited) return Fail("the process was still running 15 s after the fatal exit");
	if (code != FatalExitCode) return Fail("the fatal exit did not end the process with code 321");
	if (output.find("forced fatal exit") == std::string::npos) return Fail("no fatal error report");
	if (output.find("libc exit drain ran") == std::string::npos) {
		return Fail("the fatal exit did not go through LibcTerminate_nid_no_patch");
	}
	if (output.find("module teardown ran") != std::string::npos) {
		return Fail("module teardown ran after the fatal exit");
	}
	std::printf("kyty_shim_fatal_exit: ok\n");
	return 0;
}

}

int main(int argc, char** argv) {
	if (argc > 1 && std::strcmp(argv[1], "child") == 0) {
		return Child();
	}
	return Parent();
}
