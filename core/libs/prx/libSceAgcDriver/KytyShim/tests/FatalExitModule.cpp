#include <windows.h>

extern "C" int KytyFatalExitModuleLoaded() {
	return 1;
}

extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
	if (reason == DLL_PROCESS_DETACH) {
		const char text[] = "kyty_shim_fatal_exit: module teardown ran\n";
		DWORD      written = 0;
		WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, sizeof(text) - 1, &written, nullptr);
	}
	return TRUE;
}
