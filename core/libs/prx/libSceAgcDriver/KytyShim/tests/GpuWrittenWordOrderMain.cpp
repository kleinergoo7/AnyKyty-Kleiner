extern "C" int RunKytyGpuWrittenWordOrderTest(const char* mode);

int main(int argc, char** argv) {
	return RunKytyGpuWrittenWordOrderTest(argc > 1 ? argv[1] : "");
}
