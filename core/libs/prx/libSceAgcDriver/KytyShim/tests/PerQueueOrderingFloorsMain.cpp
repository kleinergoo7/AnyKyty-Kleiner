#include <cstring>

extern "C" int RunKytyPerQueueOrderingFloorsTest(bool bench);

int main(int argc, char** argv) {
	const bool bench = argc > 1 && std::strcmp(argv[1], "--bench") == 0;
	return RunKytyPerQueueOrderingFloorsTest(bench);
}
