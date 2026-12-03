#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RTOFFAMBIENT_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RTOFFAMBIENT_H_

#include "common/common.h"
#include "graphics/host_gpu/renderer/commandRecorder.h"

#include <cstdint>
#include <memory>

namespace Libs::Graphics {

struct PreparedBindings;
struct ShaderModule;
class RenderContext;

class RtOffAmbient {
public:
	explicit RtOffAmbient(RenderContext& context);
	~RtOffAmbient();
	KYTY_CLASS_NO_COPY(RtOffAmbient);

	[[nodiscard]] static bool Active();
	[[nodiscard]] static bool TracksProgram(uint64_t shader_hash);

	void AfterDispatch(CommandRecorder vk_buffer, const ShaderModule& module, const PreparedBindings& bindings);

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

void RunRtOffAmbient(std::unique_ptr<RtOffAmbient, void (*)(RtOffAmbient*)>& pass, RenderContext& context,
                     CommandRecorder vk_buffer, const ShaderModule& module, const PreparedBindings& bindings);

}

#endif
