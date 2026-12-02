#include <cstdio>
#include <string_view>

extern "C" int RunKytyImageWriteBackAliasTest();

int main(int argumentCount, char** arguments) {
	if (argumentCount == 2 && std::string_view(arguments[1]) == "--tracker-trace-warning-only") {
		std::fputs("kyty_shim_tracker_trace_off_warning: ok\n", stderr);
		return 0;
	}
	if (argumentCount != 1) return 1;
	return RunKytyImageWriteBackAliasTest();
}
