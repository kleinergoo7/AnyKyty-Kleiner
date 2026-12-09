#include <cstring>

extern "C" int RunKytyAsyncPipelineWaitsTest();
extern "C" int RunKytyAsyncPipelineSigtermTest();
extern "C" int RunKytyPipelineDemandHandoffTest();

int main(int argc, char** argv) {
	if (argc > 1 && std::strcmp(argv[1], "sigterm") == 0) return RunKytyAsyncPipelineSigtermTest();
	if (argc > 1 && std::strcmp(argv[1], "demand") == 0) return RunKytyPipelineDemandHandoffTest();
	return RunKytyAsyncPipelineWaitsTest();
}
