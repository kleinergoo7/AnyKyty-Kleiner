#include <cstring>

extern "C" int RunKytyComputePipelineBinariesTest();
extern "C" int RunKytyComputePipelineBinariesSeedTest();

int main(int argc, char** argv) {
	if (argc > 1 && std::strcmp(argv[1], "seed") == 0) return RunKytyComputePipelineBinariesSeedTest();
	return RunKytyComputePipelineBinariesTest();
}
