#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_GPUBREADCRUMBS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_GPUBREADCRUMBS_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace Libs::Graphics {

struct GraphicContext;
class CommandRecorder;
class CommandScheduler;
struct ShaderModule;

namespace GpuBreadcrumbs {

[[nodiscard]] bool Requested();
[[nodiscard]] bool PerOperation();
[[nodiscard]] bool Available();

[[nodiscard]] uint32_t SubmissionSlot(const char* name);
void                   MarkSubmission(GraphicContext& graphics, const CommandRecorder& command, uint32_t slot, uint64_t tick);
[[nodiscard]] std::optional<uint64_t> StartedTick(uint32_t slot, uint64_t reference);

class OperationScope {
public:
	OperationScope(CommandScheduler& scheduler, const char* kind, uint64_t submit_id, const char* callback);
	~OperationScope();
	OperationScope(const OperationScope&) = delete;
	OperationScope& operator=(const OperationScope&) = delete;

	void BeginSegment();
	void EndSegment();

	CommandScheduler& scheduler;
	uint32_t id = 0;

private:
	const char* kind;
	uint64_t submit_id;
	const char* callback;
	OperationScope* outer;
};

void BeforeSubmit(CommandScheduler& scheduler);
void AfterBegin(CommandScheduler& scheduler);
void NoteProgram(const ShaderModule& module);
void NoteDetail(std::string detail);
void NoteGpuView(const char* name, std::span<const uint8_t> bytes);
[[nodiscard]] bool NeedsBvhPaths(const ShaderModule& module);

enum class WalkerPath : uint8_t { Direct, AheadDirect, PendingWrite, Around, AheadAround, Refused };
void NoteMemoryEvent(char kind, uint64_t address, uint64_t size, uint64_t detail = 0);
void SetEventOwner(uint64_t owner);
void NoteWalkerPage(uint64_t address, WalkerPath path);
void NoteWalkerLoad(uint64_t address, uint32_t value, WalkerPath path);
[[nodiscard]] bool TakeBadDescriptorReport();
[[nodiscard]] std::string DescribeEventsNear(uint64_t address, uint64_t size, uint32_t limit);
[[nodiscard]] std::string DescribeWalkerLoads(uint32_t limit,
                                              std::string (*describe)(uint64_t address, void* context),
                                              void* context);
void ReportDeviceLost(GraphicContext& graphics, vk::Result result, const char* call, const char* scheduler, uint64_t tick);
void Shutdown(GraphicContext& graphics);

}

}

#endif
