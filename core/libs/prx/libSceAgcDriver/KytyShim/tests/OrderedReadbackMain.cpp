#include <string_view>

extern "C" int RunKytyOrderedReadbackTest(bool bench);

int main(int argc, char** argv) {
	return RunKytyOrderedReadbackTest(argc == 2 && std::string_view(argv[1]) == "--bench");
}
