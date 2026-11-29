#pragma once

#include "graphics/shader/recompiler/ir/ShaderIR.h"

namespace Libs::Graphics::ShaderRecompiler::IR {

void DiagnoseBarrierUniformity(const Decoder::Program& decoded, const CFG::Graph& cfg,
                               const Program& program, ShaderStageInputInfo input);

}
