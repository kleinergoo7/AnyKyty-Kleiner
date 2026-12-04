#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SPIRVEMITTER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SPIRVEMITTER_H_

#include "common/common.h"
#include "common/stringUtils.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <cstdint>
#include <span>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::Spirv {

inline constexpr uint32_t MeshAllocationLengthSpecId = 0;
inline constexpr uint32_t MeshAllocationBaseDwords   = 2;
inline constexpr uint32_t MeshLayerBaseSpecId        = 1;
inline constexpr uint32_t MeshLayerCountSpecId       = 2;
// The host enables all 16 viewport slots whenever a stage exports ViewportIndex,
// so the native mesh path clamps guest viewports against this count. It stays a
// specialization constant so a future host can narrow the active window without
// changing the emitted SPIR-V.
inline constexpr uint32_t MeshViewportCountSpecId    = 3;
inline constexpr uint32_t MeshViewportCountDefault   = 16;

enum class FloatMinMax : uint8_t {
	Cascade,
	OtherNanSelect,
	Exact,
};

struct Profile {
	bool maintenance8         = false;
	FloatMinMax float_min_max = FloatMinMax::Cascade;
	uint32_t device_clock_period_ps = 0;
	bool robust_buffer_access = false;
	bool r8_srgb_views   = false;
	bool r8g8_srgb_views = false;
	bool relaxed_float = false;
	bool ray_query = false;
	bool compute_derivative_quads = true;
	bool compute_derivative_linear = true;
	bool lds_lane_sync = true;
	bool native_float16 = true;
	bool f32_product_no_contraction = true;
	bool subgroup_arithmetic = true;
	bool subgroup_ballot = true;
	bool subgroup_shuffle = true;
	bool subgroup_quad = true;
	uint32_t subgroup_stages = ~0u;
	bool shader_resource_min_lod = true;
	bool mesh_lds_padding = false;
	bool maximal_reconvergence = false;
	bool subgroup_extended_types = false;
	bool mesh_as_compute = false;
	uint32_t host_subgroup_size = 0;
	bool guest_wave32 = false;
};

inline constexpr Profile DefaultProfile {};

namespace Emitter {

struct EmitterState;
uint32_t EmitHostSubgroupInvocationId(EmitterState& state);
uint32_t EmitHostSubgroupLane(EmitterState& state, uint32_t guest_lane);
uint32_t EmitGuestWaveBallot(EmitterState& state, uint32_t ballot);

}

struct SplitHints;

[[nodiscard]] bool Canonicalize(std::vector<uint32_t>& words);

std::vector<uint32_t> EmitProgram(IR::Program& program, ShaderStageInputInfo input_info,
                                  uint32_t       push_data_start_dword = 0,
                                  const Profile& profile               = DefaultProfile,
                                  bool           emit_debug_info       = false,
                                  bool           mip_stats_records     = true,
                                  SplitHints*    split_hints           = nullptr, uint8_t* bvh_paths = nullptr);

[[nodiscard]] bool     UsesMipStats(const IR::Program& program);
[[nodiscard]] std::vector<uint32_t> EmitMeshReadbackVertex(
    std::span<const IR::StageOutput> outputs, bool negative_one_to_one);
[[nodiscard]] uint32_t MeshWorkgroupBytes(std::span<const uint32_t> spirv);
}

#endif
