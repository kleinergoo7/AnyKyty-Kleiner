#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_FSRTRACE_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_FSRTRACE_H_

#include <cstdint>

namespace Libs::Graphics {

class CommandProcessor;

namespace FsrTrace {

enum class Space : std::uint32_t { Context = 0, Uconfig = 1 };

struct Snapshot {
	std::uint32_t count  = 0;
	Space         space  = Space::Context;
	std::uint32_t offset = 0;
	std::uint32_t value  = 0;
};

[[nodiscard]] bool Enabled();
void               Reset();
[[nodiscard]] Snapshot GetSnapshot();

void Record(CommandProcessor& cp, Space space, std::uint32_t offset, std::uint32_t value);

}

}

#endif
