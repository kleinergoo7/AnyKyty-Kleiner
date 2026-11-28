#include <cstring>

extern "C" int RunKytyAsyncPipelineWaitsTest();
extern "C" int RunKytyAsyncPipelineSigtermTest();

int main(int argc, char** argv) {
	if (argc > 1 && std::strcmp(argv[1], "sigterm") == 0) return RunKytyAsyncPipelineSigtermTest();
	return RunKytyAsyncPipelineWaitsTest();
}
