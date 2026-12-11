#include "graphics/host_gpu/renderer/gpuBreadcrumbs.h"

#include "graphics/host_gpu/renderer/renderDraw.h"
#include "graphics/shader/shaderCompiler.h"
#include "graphics/host_gpu/renderer/cxCompat.h"
#include "graphics/host_gpu/renderer/rayTracing.h"
#include "graphics/guest_gpu/scout.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"

#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/frameProfile.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/spscQueue.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "common/timer.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/loadingDiag.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/dynamicState.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/drawTemplates.h"
#include "graphics/host_gpu/renderer/gpuBreadcrumbs.h"
#include "graphics/host_gpu/renderer/meshDrawSplit.h"
#include "graphics/shader/meshFallback.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "prx/libSceAgcDriver/Execution/include/FrameCaptureHook.hpp"
#include "graphics/host_gpu/renderer/pipeline/storedSpirv.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/native_backend/adapter/memoryTrackerBacking.h"
#include "graphics/native_backend/backend/vulkanBackend.h"
#include "graphics/native_backend/meshlet.h" // MESH-SHADOW probe (ValidateMeshletDesc only)
#include "graphics/native_backend/resourceBroker/resourceBroker.h"
#include "graphics/native_backend/production/productionBroker.h"
#include <unordered_map>
#include <map>
#include "loader/systemContent.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "common/skipLog.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/BufferFormat.h"
#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"
#include "kernel/eventQueue.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <fstream>
#include <immintrin.h>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <xxhash.h>
#include <new>
#include <optional>
#include <span>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <string>
#include <string_view>
#include <vector>
#include <xxhash.h>

namespace Libs::Graphics {

static std::atomic<uint32_t> g_draw_state_log_count   = 0;
static std::atomic<uint32_t> g_draw_input_log_count   = 0;
static std::atomic<uint32_t> g_mrt_state_log_count    = 0;
static std::atomic<uint32_t> g_loading_diag_log_count = 0;
static std::atomic<uint32_t> g_loading_diag_raw_log_count = 0;

static std::atomic<uint32_t> g_framebuffer_skip_log_count = 0;

static float ConvertPolygonOffsetConstantFactor(float guest_factor, const HW::PolyOffset& offset,
                                                vk::Format host_depth_format) {
	if (offset.db_is_float_fmt) {
		return guest_factor;
	}

	int host_depth_bits = 0;
	switch (host_depth_format) {
		case vk::Format::eD16Unorm:
		case vk::Format::eD16UnormS8Uint: host_depth_bits = 16; break;
		case vk::Format::eD24UnormS8Uint: host_depth_bits = 24; break;
		default:
			return guest_factor;
	}
	return std::ldexp(guest_factor, host_depth_bits + offset.neg_num_db_bits);
}

static const char* RenderColorTypeName(const RenderColorInfo& color) {
	return color.image_id ? "RenderTexture" : "NoColorOutput";
}

static void LogFramebufferSkip(const char* draw_name, const RenderDepthInfo& depth,
                               const CommandBuffer& buffer, uint32_t index_count, uint32_t flags) {
	const auto& ctx  = buffer.GetRegisters();
	const auto& ucfg = buffer.GetUserConfig();
	if (!graphics_debug_dump_enabled()) {
		return;
	}

	auto log_id = g_framebuffer_skip_log_count.fetch_add(1, std::memory_order_relaxed);
	if (log_id >= 128) {
		return;
	}

	LOGF("DrawFramebufferSkip[%u]: %s depth_format=%s depth_image=%s depth_vaddr_num=%d "
	     "target_mask=0x%08" PRIx32 " prim=%u index_count=%u flags=0x%08" PRIx32 "\n",
	     log_id, draw_name, vk::to_string(depth.desc.view_info.format).c_str(),
	     depth.image_id ? "yes" : "no",
	     static_cast<int>(!depth.desc.info.data.Empty()) +
	         static_cast<int>(depth.desc.info.HasStencil()),
	     ctx.GetRenderTargetMask(), static_cast<uint32_t>(ucfg.GetPrimType()), index_count, flags);
}

static void LogMrtState(const char* draw_name, const CommandBuffer& buffer,
                        const ShaderPixelInputInfo& ps_input_info) {
	const auto& ctx            = buffer.GetRegisters();
	const auto& sh_regs        = ctx.GetShaderRegisters();
	const auto  rt_mask        = ctx.GetRenderTargetMask();
	const auto  cb_shader_mask = sh_regs.m_cbShaderMask;
	const auto& bc0            = ctx.GetBlendControl(0);

	auto log_id = g_mrt_state_log_count.fetch_add(1);
	if (log_id >= 32) {
		return;
	}

	LOGF("MrtState[%u]: %s rt_mask=0x%08" PRIx32 " cb_shader_mask=0x%08" PRIx32
	     " blend0=%s src=%u dst=%u alpha_src=%u alpha_dst=%u sep_alpha=%s\n",
	     log_id, draw_name, rt_mask, cb_shader_mask, bc0.enable ? "true" : "false",
	     bc0.color_srcblend, bc0.color_destblend, bc0.alpha_srcblend, bc0.alpha_destblend,
	     bc0.separate_alpha_blend ? "true" : "false");

	for (uint32_t i = 0; i < 8; i++) {
		const auto& rt  = ctx.GetRenderTarget(i);
		const auto& bc  = ctx.GetBlendControl(i);
		const auto  ctm = (rt_mask >> (i * 4u)) & 0x0fu;
		const auto  csm = (cb_shader_mask >> (i * 4u)) & 0x0fu;

		if (rt.base.addr == 0 && ps_input_info.target_output_mode[i] == 0 && ctm == 0 && csm == 0 &&
		    !bc.enable) {
			continue;
		}

		LOGF("MrtState[%u]: slot=%u addr=0x%010" PRIx64
		     " target_mask=0x%x shader_mask=0x%x out_mode=%u"
		     " fmt=0x%08" PRIx32 " nfmt=0x%08" PRIx32 " order=0x%08" PRIx32
		     " width=%u height=%u tile=%u"
		     " blend=%s src=%u dst=%u alpha_src=%u alpha_dst=%u\n",
		     log_id, i, rt.base.addr, ctm, csm, ps_input_info.target_output_mode[i],
		     static_cast<uint32_t>(rt.info.format), static_cast<uint32_t>(rt.info.channel_type),
		     static_cast<uint32_t>(rt.info.channel_order), rt.attrib2.width + 1,
		     rt.attrib2.height + 1, static_cast<uint32_t>(rt.attrib3.tile_mode),
		     bc.enable ? "true" : "false", bc.color_srcblend, bc.color_destblend, bc.alpha_srcblend,
		     bc.alpha_destblend);
	}
}

static void LogDrawTargetState(const char* draw_name, const RenderColorInfo& color,
                               const RenderDepthInfo& depth, const CommandBuffer& buffer,
                               const ShaderPixelInputInfo& ps_input_info, uint32_t index_count,
                               uint32_t flags) {
	const auto& ctx  = buffer.GetRegisters();
	const auto& ucfg = buffer.GetUserConfig();
	if (!color.image_id) {
		return;
	}

	auto log_id = g_draw_state_log_count.fetch_add(1);
	if (log_id >= 192) {
		return;
	}

	const auto& cc             = ctx.GetColorControl();
	const auto& bc             = ctx.GetBlendControl(color.target_slot);
	const auto& dc             = ctx.GetDepthControl();
	const auto& vp             = ctx.GetScreenViewport();
	const auto& vp0            = vp.viewports[0];
	const auto& ps_resources   = ps_input_info.stage.module->info.info;
	const auto  sampled_images = std::count_if(
	    ps_resources.images.begin(), ps_resources.images.end(), [](const auto& image) {
		    return image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled;
	    });

	const auto extent = color.Extent();
	const auto sc     = calc_final_scissor(vp, ctx.GetScanModeControl(), extent, 0);

	LOGF(
	    "DrawTargetState[%u]: frame=%d %s target=%s addr=0x%010" PRIx64
	    " extent=%ux%u prim=%u index_count=%u flags=0x%08" PRIx32 " color_mask=0x%08" PRIx32
	    " cc_mode=%u cc_op=0x%02x"
	    " blend=%s src=%u dst=%u comb=%u ps_tex=%d sampled=%d storage=%d ps_kill=%s target_mode0=%u"
	    " depth_test=%s depth_write=%s depth_func=%u depth_clear=%s viewport=(%.1f,%.1f %.1fx%.1f) "
	    "scissor=(%d,%d)-(%d,%d)\n",
	    log_id, buffer.GetContext().GetGpu().GetFrameNum(), draw_name, RenderColorTypeName(color),
	    color.desc.info.data.address, extent.width, extent.height,
	    static_cast<uint32_t>(ucfg.GetPrimType()), index_count, flags, ctx.GetRenderTargetMask(),
	    cc.mode, cc.op,
	    bc.enable ? "true" : "false", bc.color_srcblend, bc.color_destblend, bc.color_comb_fcn,
	    static_cast<int>(ps_resources.images.size()), static_cast<int>(sampled_images),
	    static_cast<int>(ps_resources.images.size() - sampled_images),
	    ps_input_info.ps_pixel_kill_enable ? "true" : "false", ps_input_info.target_output_mode[0],
	    dc.z_enable ? "true" : "false", dc.z_write_enable ? "true" : "false", dc.zfunc,
	    depth.depth_clear_enable ? "true" : "false", vp0.xoffset - vp0.xscale,
	    vp0.yoffset - vp0.yscale, vp0.xscale * 2.0f, vp0.yscale * 2.0f, sc.left, sc.top, sc.right,
	    sc.bottom);

	LogMrtState(draw_name, buffer, ps_input_info);
}

static void LogDrawInputState(const CommandBuffer& buffer, const RenderColorInfo& color,
                              const ShaderVertexInputInfo& vs_input_info,
                              uint32_t index_type_and_size, uint32_t index_count,
                              const void* index_addr) {
	auto log_id = g_draw_input_log_count.fetch_add(1);
	if (log_id >= 64) {
		return;
	}

	LOGF("DrawInputState[%u]: frame=%d target=%s addr=0x%010" PRIx64
	     " index_type=%u index_count=%u index_addr=0x%016" PRIx64
	     " vs_resources=%d vs_buffers=%d\n",
	     log_id, buffer.GetContext().GetGpu().GetFrameNum(), RenderColorTypeName(color),
	     color.desc.info.data.address, index_type_and_size, index_count,
	     reinterpret_cast<uint64_t>(index_addr), vs_input_info.resources_num,
	     vs_input_info.buffers_num);

	for (int bi = 0; bi < vs_input_info.buffers_num; bi++) {
		const auto& b = vs_input_info.buffers[bi];
		LOGF("DrawInputState[%u]: vb[%d] addr=0x%010" PRIx64
		     " stride=%u records=%u fetch_index=%u\n",
		     log_id, bi, b.addr, b.stride, b.num_records, b.fetch_index);

		const auto* bytes = reinterpret_cast<const uint8_t*>(b.addr);
		if (bytes != nullptr && b.stride != 0) {
			const uint32_t records = std::min<uint32_t>(b.num_records, 4u);
			for (uint32_t rec = 0; rec < records; rec++) {
				const auto* rec_bytes = bytes + static_cast<uint64_t>(rec) * b.stride;
				const auto  dword_num = std::min<uint32_t>(b.stride / 4u, 12u);
				uint32_t    raw[12]   = {};
				float       flt[12]   = {};
				for (uint32_t i = 0; i < dword_num; i++) {
					std::memcpy(&raw[i], rec_bytes + i * 4u, sizeof(raw[i]));
					std::memcpy(&flt[i], rec_bytes + i * 4u, sizeof(flt[i]));
				}
				LOGF("DrawInputState[%u]: vb[%d].rec[%u] stride=%u dwords=%u raw=%08" PRIx32
				     " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32
				     " %08" PRIx32 " %08" PRIx32 " %08" PRIx32
				     " f=(%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f)\n",
				     log_id, bi, rec, b.stride, dword_num, raw[0], raw[1], raw[2], raw[3], raw[4],
				     raw[5], raw[6], raw[7], raw[8], flt[0], flt[1], flt[2], flt[3], flt[4], flt[5],
				     flt[6], flt[7], flt[8]);

				for (int ai = 0; ai < vs_input_info.resources_num; ai++) {
					const auto& r  = vs_input_info.resources[ai];
					const auto& rd = vs_input_info.resources_dst[ai];
					if (rd.buffer_index != bi) {
						continue;
					}
					const auto offset = static_cast<uint32_t>(r.Base48() - b.addr);
					if (offset + 4u <= b.stride &&
					    r.Format() == Prospero::BufferFormat::k8_8_8_8UNorm) {
						uint32_t packed = 0;
						std::memcpy(&packed, rec_bytes + offset, sizeof(packed));
						const auto r8 = (packed >> 0u) & 0xffu;
						const auto g8 = (packed >> 8u) & 0xffu;
						const auto b8 = (packed >> 16u) & 0xffu;
						const auto a8 = (packed >> 24u) & 0xffu;
						LOGF("DrawInputState[%u]: vb[%d].rec[%u].attr[%d] dst=v%d fmt=56 "
						     "rgba8=%02" PRIx32 "%02" PRIx32 "%02" PRIx32 "%02" PRIx32
						     " rgba=(%.3f,%.3f,%.3f,%.3f)\n",
						     log_id, bi, rec, ai, rd.register_start, r8, g8, b8, a8,
						     static_cast<double>(r8) / 255.0, static_cast<double>(g8) / 255.0,
						     static_cast<double>(b8) / 255.0, static_cast<double>(a8) / 255.0);
					}
				}
			}
		}

		for (int ai = 0; ai < vs_input_info.resources_num; ai++) {
			const auto& r  = vs_input_info.resources[ai];
			const auto& rd = vs_input_info.resources_dst[ai];
			if (rd.buffer_index != bi) {
				continue;
			}
			LOGF("DrawInputState[%u]: attr[%d] offset=%u dst=v%d regs=%d fetch_index=%u "
			     "sharp=%08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 "\n",
			     log_id, ai, static_cast<uint32_t>(r.Base48() - b.addr), rd.register_start,
			     rd.registers_num, rd.fetch_index, r.fields[0], r.fields[1], r.fields[2], r.fields[3]);
		}
	}
}

void RenderExecutor::UpdateGraphicsDynamicStateValues(const CommandBuffer& buffer, DynamicState& dynamic_state,
                                                      bool indexed_viewports, const RenderDepthInfo& depth,
                                                      const RenderState& rendering) {
	KYTY_PROFILER_FUNCTION();

	const auto& ctx = buffer.GetRegisters();
	const auto&        vp  = ctx.GetScreenViewport();
	const vk::Extent2D framebuffer_extent {rendering.width, rendering.height};
	constexpr uint32_t viewport_slots = std::size(HW::ScreenViewport {}.viewports);
	// The native mesh emitter clamps guest ViewportIndex against this default when
	// indexed viewports are enabled; keep the two constants in sync.
	static_assert(viewport_slots ==
	              Libs::Graphics::ShaderRecompiler::Spirv::MeshViewportCountDefault,
	              "mesh viewport clamp must match the indexed-viewport count");
	std::array<vk::Viewport, viewport_slots> viewports {};
	std::array<vk::Rect2D, viewport_slots>   scissors {};
	const uint32_t viewport_count = indexed_viewports ? viewport_slots : 1;
	for (uint32_t i = 0; i < viewport_count; i++) {
		const auto& guest    = vp.viewports[i];
		auto&       viewport = viewports[i];
		if (ctx.GetClipControl().clip_disable) {
			const auto& limits = buffer.GetGraphics().GetPhysicalDeviceProperties().limits;
			viewport.width  = static_cast<float>(std::min(limits.maxViewportDimensions[0], 16384u));
			viewport.height = static_cast<float>(std::min(limits.maxViewportDimensions[1], 16384u));
		} else {
			viewport.x      = guest.xoffset - guest.xscale;
			viewport.y      = guest.yoffset - guest.yscale;
			viewport.width  = guest.xscale * 2.0f;
			viewport.height = guest.yscale * 2.0f;
		}
		viewport.minDepth =
		    guest.zoffset - (ctx.GetClipControl().dx_clip_space ? 0.0f : guest.zscale);
		viewport.maxDepth = guest.zscale + guest.zoffset;

		const auto final_scissor =
		    calc_final_scissor(vp, ctx.GetScanModeControl(), framebuffer_extent, i);
		auto& scissor  = scissors[i];
		scissor.offset = {final_scissor.left, final_scissor.top};
		scissor.extent = {static_cast<uint32_t>(final_scissor.right - final_scissor.left),
		                  static_cast<uint32_t>(final_scissor.bottom - final_scissor.top)};
		if (viewport.width == 0.0f) {
			viewport.width = 1.0f;
			scissor.extent = {0, 0};
		}
	}
	dynamic_state.SetViewports(std::span {viewports}.first(viewport_count));
	dynamic_state.SetScissors(std::span {scissors}.first(viewport_count));

	float line_width = ctx.GetLineWidth();
	if (line_width != 1.0f) {
		static bool logged = false;
		if (!logged) {
			LOGF("Render: temporary: clamping Vulkan line width %f to 1.0 because wideLines is "
			     "not enabled\n",
			     line_width);
			logged = true;
		}
		line_width = 1.0f;
	}
	dynamic_state.SetLineWidth(line_width);
	const auto&      blend = ctx.GetBlendColor();
	const std::array blend_constants {blend.red, blend.green, blend.blue, blend.alpha};
	dynamic_state.SetBlendConstants(blend_constants);
	dynamic_state.SetDepthTestEnabled(depth.depth_test_enable);
	dynamic_state.SetDepthWriteEnabled(depth.depth_write_enable);
	dynamic_state.SetDepthCompareOp(depth.depth_compare_op);
	dynamic_state.SetDepthClipEnabled(ctx.GetClipControl().IsZClipEnabled());
#if !defined(__APPLE__)
	dynamic_state.SetDepthBoundsTestEnabled(depth.depth_bounds_test_enable);
	if (depth.depth_bounds_test_enable) {
		dynamic_state.SetDepthBounds(ctx.GetDepthBoundsMin(), ctx.GetDepthBoundsMax());
	}
#endif

	const auto& mode              = ctx.GetModeControl();
	const auto& poly_offset       = ctx.GetPolyOffset();
	const bool  use_front         = mode.poly_offset_front_enable && !mode.cull_front;
	const bool  use_back          = mode.poly_offset_back_enable && !mode.cull_back;
	const bool  depth_bias_enable = use_front || use_back;
	dynamic_state.SetDepthBiasEnabled(depth_bias_enable);
	if (depth_bias_enable) {
		const float guest_constant_factor =
		    use_front ? poly_offset.front_offset : poly_offset.back_offset;
		const float constant_factor = ConvertPolygonOffsetConstantFactor(
		    guest_constant_factor, poly_offset, depth.desc.view_info.format);
		const float slope_factor =
		    (use_front ? poly_offset.front_scale : poly_offset.back_scale) / 16.0f;
		dynamic_state.SetDepthBias(constant_factor, poly_offset.clamp, slope_factor);
	}

	vk::CullModeFlags cull_mode {};
	if (!Prospero::IsRectList(buffer.GetUserConfig().GetPrimType())) {
		if (mode.cull_front) {
			cull_mode |= vk::CullModeFlagBits::eFront;
		}
		if (mode.cull_back) {
			cull_mode |= vk::CullModeFlagBits::eBack;
		}
	}
	dynamic_state.SetCullMode(cull_mode);
	dynamic_state.SetFrontFace(mode.face ? vk::FrontFace::eClockwise
	                                     : vk::FrontFace::eCounterClockwise);

	dynamic_state.SetStencilTestEnabled(depth.stencil_test_enable);
	if (depth.stencil_test_enable) {
		const auto& front = depth.stencil_front;
		const auto& back  = depth.stencil_back;
		dynamic_state.SetStencilOps({front.failOp, front.passOp, front.depthFailOp, front.compareOp},
		                            {back.failOp, back.passOp, back.depthFailOp, back.compareOp});
		dynamic_state.SetStencilCompareMasks(front.compareMask, back.compareMask);
		dynamic_state.SetStencilWriteMasks(front.writeMask, back.writeMask);
		dynamic_state.SetStencilReferences(front.reference, back.reference);
	}
}

static void UpdateGraphicsDynamicState(const CommandBuffer& buffer, DynamicState& dynamic_state,
                                       const ShaderVertexInputInfo& vs_input_info,
                                       const RenderDepthInfo& depth, const RenderState& rendering) {
	const auto& outputs = vs_input_info.stage.module->info.info.outputs;
	const bool  indexed_viewports =
	    std::any_of(outputs.begin(), outputs.end(), [](const auto& output) {
		    return output.kind == ShaderRecompiler::IR::StageOutputKind::ViewportIndex;
	    });
	RenderExecutor::UpdateGraphicsDynamicStateValues(buffer, dynamic_state, indexed_viewports, depth, rendering);
}

static void PrepareDrawRayTracing(RenderContext& context, CommandBuffer& buffer, const PreparedBindings& bindings) {
	auto* native_rt = context.GetRayTracing();
	if (native_rt == nullptr || !native_rt->Enabled() || bindings.runtime == nullptr || bindings.runtime->module == nullptr) {
		return;
	}
	const auto& module = *bindings.runtime->module;
	const auto& info   = module.info.info;
	RayTracing::TlasSource source;
	if (!info.bvh || !RayTracing::FindTlasSource(info, source) || source.user_sgpr + 1 >= HW::UserSgprInfo::SGPRS_MAX) {
		return;
	}
	const auto& user    = buffer.GetShaders().GetPs().ps_user_sgpr.value;
	const auto  pointer = context.RayQueryUserPointer(source, user);
	const auto frame = static_cast<uint64_t>(context.GetGpu().GetFrameNum());
	RayTracing::Preparation preparation {.tick          = context.GetCommandScheduler().CurrentTick(),
	                                     .frame         = frame,
	                                     .user_pointer  = pointer,
	                                     .generation    = native_rt->Generation(),
	                                     .header_offset = source.header_offset,
	                                     .root          = source.root,
	                                     .layout        = source.layout};
	bool known = true;
	if ((source.layout[3] & RayTracing::PsrHeaderLayout) != 0 || source.header != 0 ||
	    RayTracing::HeaderInUserData(source)) {
		preparation.header = RayTracing::HeaderInUserData(source) ? RayTracing::UserDataHeader(pointer) : source.header;
	} else if (const auto& words = bindings.runtime->resources->flattened_srt;
	           bindings.flattened_srt.buffer && (uint64_t {source.header_slots[0]} + 1) * 4 <= bindings.flattened_srt.range &&
	           (uint64_t {source.header_slots[1]} + 1) * 4 <= bindings.flattened_srt.range) {
		known = bindings.flattened_srt_known && source.header_slots[0] < words.size() &&
		        source.header_slots[1] < words.size();
		if (known) {
			preparation.header = uint64_t {words[source.header_slots[0]]} | uint64_t {words[source.header_slots[1]]} << 32u;
		}
	}
	const auto& extras = info.ray_query_extra_sources;
	if (extras.empty() && known && native_rt->Prepared(preparation)) {
		return;
	}
	buffer.EndRendering();
	native_rt->Prepare(buffer.Handle(), pointer, source, bindings.flattened_srt, frame, module.info.shader_hash);
	if (extras.empty() && known) {
		native_rt->KeepPrepared(preparation);
	}
	for (uint32_t index = 0; index < extras.size(); index++) {
		const auto extra = RayTracing::ExtraTlasSource(extras[index]);
		if (extra.user_sgpr + 1 >= HW::UserSgprInfo::SGPRS_MAX) {
			native_rt->InvalidateContext(buffer.Handle(), index + 1);
			continue;
		}
		const auto extra_pointer = context.RayQueryUserPointer(extra, user);
		native_rt->Prepare(buffer.Handle(), extra_pointer, extra, bindings.flattened_srt, frame, module.info.shader_hash,
		                   false, false, index + 1);
	}
}

static bool DrawHasValidVertexShader(const HW::Shader& sh_ctx) {

	const auto& vs = sh_ctx.GetVs();
	return vs.es_regs.data_addr != 0;
}

struct RenderExecutor::DrawRenderStorage {
	DrawRenderState state {};
	bool tessellation_stages_written = false;
};
static_assert(std::is_trivially_destructible_v<DrawRenderState>);

template <typename T>
static void ValueInitialize(T& object) {
	::new (static_cast<void*>(std::addressof(object))) T {};
}

struct RenderExecutor::ResolvedDraw {
	DrawRenderStorage storage;
	ProgramResolution programs;
	ShaderComputeInputInfo compute;
	const ShaderModule*    compute_module = nullptr;
	uint64_t               resource_key = 0;
	std::atomic_bool       busy {false};
	enum : uint8_t { Ready, Pending, Failed };
	std::atomic<uint8_t> state {Ready};

	void ReleaseLargeReadLog() {
		constexpr size_t MaxRetainedBytes = 256 * 1024;
		if (programs.reads.WordCount() >= MaxRetainedBytes / sizeof(uint32_t)) {
			programs.reads = {};
		}
	}
};

struct RenderExecutor::ResolvedDrawRing {
	static constexpr size_t Size = 320;

	std::array<ResolvedDraw, Size> draws;
	size_t                         next = 0;
};

#if defined(ANYPS5_KYTY)
namespace {
std::atomic<uint64_t> g_flat_defer_resolutions {0};
std::atomic<uint64_t> g_flat_defer_words {0};
std::atomic<uint64_t> g_flat_defer_gpu_words {0};
std::atomic<uint64_t> g_flat_defer_line {0};

void NoteFlatDefer(uint32_t words, uint32_t gpu_words) {
	const auto now = static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	        .count());
	auto last = g_flat_defer_line.load(std::memory_order_relaxed);
	if (last == 0) {
		g_flat_defer_line.compare_exchange_strong(last, now, std::memory_order_relaxed);
	} else if (now - last >= 10'000'000'000ull &&
	           g_flat_defer_line.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-flat-defer] summary of the last {:.1f} s: {} deferred resolutions, {} deferred words; {} of the words "
		    "left to a GPU copy\n",
		    static_cast<double>(now - last) / 1e9, g_flat_defer_resolutions.exchange(0, std::memory_order_relaxed),
		    g_flat_defer_words.exchange(0, std::memory_order_relaxed),
		    g_flat_defer_gpu_words.exchange(0, std::memory_order_relaxed)));
	}
	g_flat_defer_resolutions.fetch_add(1, std::memory_order_relaxed);
	g_flat_defer_words.fetch_add(words, std::memory_order_relaxed);
	g_flat_defer_gpu_words.fetch_add(gpu_words, std::memory_order_relaxed);
}
}
#endif

void RenderExecutor::ReleaseResolvedDraw(ResolvedDraw* resolved) noexcept {
	(void)WaitResolvedDraw(resolved);
	resolved->ReleaseLargeReadLog();
	resolved->busy.store(false, std::memory_order_release);
}

RenderExecutor::ResolvedDraw* RenderExecutor::WaitResolvedDraw(ResolvedDraw* resolved) noexcept {
	auto state = resolved->state.load(std::memory_order_acquire);
	for (Common::SpinWait wait; state == ResolvedDraw::Pending;
	     state = resolved->state.load(std::memory_order_acquire)) {
		if (!wait.Spin()) {
			std::this_thread::yield();
		}
	}
	return state == ResolvedDraw::Ready ? resolved : nullptr;
}

namespace {
constexpr size_t   RefusedCauses        = static_cast<size_t>(StaleRead::Count);
constexpr size_t   ExecuteCauses        = static_cast<size_t>(RenderExecutor::ExecuteCause::Count);
constexpr size_t   ShapeRefusal         = static_cast<size_t>(StaleRead::None);
constexpr size_t   AheadRefusals        = static_cast<size_t>(AheadRefusal::Count);
constexpr uint32_t RevalidationSampling = 16;

struct alignas(64) ExecuteResolveCounters {
	std::array<std::atomic<uint64_t>, 2>                                 used {};
	std::array<std::atomic<uint64_t>, 2>                                 used_around {};
	std::array<std::atomic<uint64_t>, 2>                                 table {};
	std::atomic<uint64_t>                                                table_bare {0};
	std::array<std::atomic<uint64_t>, 2>                                 unused {};
	std::array<std::array<std::atomic<uint64_t>, RefusedCauses>, 2>      refused {};
	std::array<std::array<std::atomic<uint64_t>, ExecuteCauses>, 2>      here {};
	std::array<std::atomic<uint64_t>, 2>                                 here_ns {};
	std::atomic<uint64_t>                                                revalidation_ns {0};
};

struct alignas(64) AheadResolveCounters {
	std::array<std::atomic<uint64_t>, 2>                                 prepared {};
	std::array<std::array<std::atomic<uint64_t>, AheadRefusals>, 2>      refused {};
	std::atomic<uint64_t>                                                table_skips {0};
	std::array<std::atomic<uint64_t>, 2>                                 ns {};
};

ExecuteResolveCounters g_execute_resolve;
AheadResolveCounters   g_ahead_resolve;
std::atomic<uint64_t>  g_resolve_line {0};

void Bump(std::atomic<uint64_t>& counter, uint64_t value = 1) {
	counter.fetch_add(value, std::memory_order_relaxed);
}

uint64_t Take(std::atomic<uint64_t>& counter) {
	return counter.exchange(0, std::memory_order_relaxed);
}

void NoteAheadRefusal(bool dispatch, AheadRefusal refusal) {
	Bump(g_ahead_resolve.refused[dispatch ? 1 : 0][static_cast<size_t>(refusal)]);
}
}

void RenderExecutor::NoteAhead(bool dispatch, AheadNote note, uint64_t ns) noexcept {
	const size_t kind = dispatch ? 1 : 0;
	if (note == AheadNote::Prepared) {
		Bump(g_ahead_resolve.prepared[kind]);
	} else if (note == AheadNote::TableSkip) {
		Bump(g_ahead_resolve.table_skips);
	}
	Bump(g_ahead_resolve.ns[kind], ns);
}

RenderExecutor::ResolveCountersSnapshot RenderExecutor::ResolveCounters() noexcept {
	ResolveCountersSnapshot snapshot;
	for (size_t kind = 0; kind < 2; ++kind) {
		snapshot.used[kind] = g_execute_resolve.used[kind].load(std::memory_order_relaxed);
		uint64_t here_sum   = 0;
		for (size_t cause = 0; cause < ExecuteCauses; ++cause) {
			here_sum += g_execute_resolve.here[kind][cause].load(std::memory_order_relaxed);
		}
		snapshot.here_total[kind]        = here_sum;
		snapshot.here_revalidation[kind] =
		    g_execute_resolve.here[kind][static_cast<size_t>(ExecuteCause::Revalidation)].load(std::memory_order_relaxed);
		snapshot.here_ns[kind] = g_execute_resolve.here_ns[kind].load(std::memory_order_relaxed);
		snapshot.ahead_image_heap_refused[kind] =
		    g_ahead_resolve.refused[kind][static_cast<size_t>(AheadRefusal::ImageHeap)].load(std::memory_order_relaxed);
	}
	return snapshot;
}

void RenderExecutor::BeginAheadOperation(ResolvedDraw* resolved, AheadNote note) noexcept {
	UseResolvedDraw(resolved);
	m_ahead_note     = note;
	m_ahead_present  = m_resolved_draw != nullptr;
	m_ahead_dispatch = m_ahead_present && m_resolved_draw->compute_module != nullptr;
	m_ahead_taken    = false;
	m_ahead_table    = false;
}

void RenderExecutor::EndAheadOperation() noexcept {
	if (m_ahead_present && !m_ahead_taken) {
		const size_t kind = m_ahead_dispatch ? 1 : 0;
		Bump(m_ahead_table ? g_execute_resolve.table[kind] : g_execute_resolve.unused[kind]);
	} else if (!m_ahead_present && m_ahead_table) {
		Bump(g_execute_resolve.table_bare);
	}
	m_resolved_draw  = nullptr;
	m_resolved_reads = nullptr;
	m_ahead_present  = false;
	m_ahead_taken   = false;
	m_ahead_table   = false;
}

RenderExecutor::ExecuteCause RenderExecutor::MissingAheadCause() const noexcept {
	if (m_ahead_taken) return ExecuteCause::Again;
	if (m_ahead_present) return ExecuteCause::Revalidation;
	switch (m_ahead_note) {
		case AheadNote::TableSkip: return ExecuteCause::TableSkip;
		case AheadNote::NotPrepared: return ExecuteCause::NotPrepared;
		default: return ExecuteCause::Other;
	}
}

bool RenderExecutor::RevalidateAhead(ResolvedDraw& resolved, bool dispatch) {
	const bool sampled = m_revalidations++ % RevalidationSampling == 0;
	const auto begin   = sampled ? Common::SteadyNs() : 0;
#if defined(ANYPS5_KYTY)
	const bool valid = dispatch ? resolved.programs.Revalidate(true, &resolved.compute_module->info)
	                            : resolved.programs.Revalidate();
#else
	const bool valid = dispatch ? resolved.programs.Revalidate(true) : resolved.programs.Revalidate();
#endif
	if (sampled) Bump(g_execute_resolve.revalidation_ns, (Common::SteadyNs() - begin) * RevalidationSampling);
	const size_t kind = dispatch ? 1 : 0;
	if (!valid) {
		Bump(g_execute_resolve.refused[kind][static_cast<size_t>(resolved.programs.reads.Stale())]);
	} else if (!dispatch) {
		Bump(g_execute_resolve.used[kind]);
		if (resolved.programs.reads.ReadAroundGpuWrites()) Bump(g_execute_resolve.used_around[kind]);
	}
	return valid;
}

const ShaderModule* RenderExecutor::ResolveComputeHere(const HW::ComputeShaderInfo& regs,
                                                       ShaderComputeInputInfo&      input_info) {
	const auto begin  = Common::SteadyNs();
	const auto* module = m_context.GetPipelineCache().GetComputeProgram(regs, input_info);
	Bump(g_execute_resolve.here_ns[1], Common::SteadyNs() - begin);
	Bump(g_execute_resolve.here[1][static_cast<size_t>(m_execute_cause)]);
	return module;
}

void RenderExecutor::LogResolveSummary() {
	Common::SkipLog::Summarize(m_context.FrameNumber());
	const auto now  = Common::SteadyNs();
	auto       last = g_resolve_line.load(std::memory_order_relaxed);
	if (last == 0) {
		g_resolve_line.store(now, std::memory_order_relaxed);
		m_resolve_frames = m_context.FrameNumber();
		return;
	}
	if (now - last < 10'000'000'000ull) return;
	g_resolve_line.store(now, std::memory_order_relaxed);
	const auto frame_now = m_context.FrameNumber();
	const auto frames    = frame_now - m_resolve_frames;
	m_resolve_frames     = frame_now;
	const auto per_frame = [&](uint64_t ns) {
		return frames != 0 ? static_cast<double>(ns) / 1e6 / static_cast<double>(frames) : 0.0;
	};
	const auto execute_side = [&](size_t kind) {
		std::array<uint64_t, RefusedCauses> refused {};
		uint64_t                            refused_total = 0;
		for (size_t i = 0; i < RefusedCauses; i++) refused_total += refused[i] = Take(g_execute_resolve.refused[kind][i]);
		std::array<uint64_t, ExecuteCauses> here {};
		uint64_t                            here_total = 0;
		for (size_t i = 0; i < ExecuteCauses; i++) here_total += here[i] = Take(g_execute_resolve.here[kind][i]);
		return fmt::format(
		    "ahead used {} (read around GPU writes {}), dropped for the table path {}, dropped unused {}, refused by "
		    "revalidation {} (shape {}, failed {}, zero test {}, CPU write {}, GPU write {}, strict read {}, GPU write since "
		    "the read around it {}); resolved by execute {} (table hint skip {}, revalidation {}, not prepared {}, again in "
		    "the operation {}, other {}){}",
		    Take(g_execute_resolve.used[kind]), Take(g_execute_resolve.used_around[kind]),
		    Take(g_execute_resolve.table[kind]), Take(g_execute_resolve.unused[kind]), refused_total, refused[0],
		    refused[1], refused[2], refused[3], refused[4], refused[5], refused[6], here_total, here[0], here[1], here[2],
		    here[3], here[4],
		    kind == 0 ? fmt::format(", table path with nothing prepared {}", Take(g_execute_resolve.table_bare))
		              : std::string {});
	};
	const auto resolve_side = [&](size_t kind) {
		std::array<uint64_t, AheadRefusals> refused {};
		uint64_t                            total = 0;
		for (size_t i = 0; i < AheadRefusals; i++) total += refused[i] = Take(g_ahead_resolve.refused[kind][i]);
		return fmt::format("prepared {}, refused {} (read {}, stage {}, compiling {}, shape {}, calls {}, image heap {}, "
		                   "materialize {}, variant {}, GPU read variant {}, other {})",
		                   Take(g_ahead_resolve.prepared[kind]), total, refused[1], refused[2], refused[3], refused[4],
		                   refused[5], refused[6], refused[7], refused[8], refused[9], refused[0]);
	};
	const auto draws_here      = Take(g_execute_resolve.here_ns[0]);
	const auto dispatches_here = Take(g_execute_resolve.here_ns[1]);
	const auto draws_ahead     = Take(g_ahead_resolve.ns[0]);
	const auto dispatches_ahead = Take(g_ahead_resolve.ns[1]);
	const auto execute_draws      = execute_side(0);
	const auto execute_dispatches = execute_side(1);
	const auto ahead_draws        = resolve_side(0);
	const auto ahead_dispatches   = resolve_side(1);
	const auto around             = Libs::LibKernel::Memory::TakeAheadAroundReads();
	Log::WriteToConsoleAndLog(fmt::format(
	    "[kyty-resolve] summary of the last {:.1f} s, {} frames: draws: {}; dispatches: {}; resolve thread: draws {}, "
	    "skipped by the table hint {}; dispatches {}; walker loads on GPU written pages: read around GPU writes {}, "
	    "refused on GPU written lines {}, pages refused for images {}; ms per frame: execute resolution {:.2f} (draws "
	    "{:.2f}, dispatches {:.2f}), execute revalidation {:.2f}, resolve thread resolution {:.2f} (draws {:.2f}, "
	    "dispatches {:.2f})\n",
	    static_cast<double>(now - last) / 1e9, frames, execute_draws, execute_dispatches, ahead_draws,
	    Take(g_ahead_resolve.table_skips), ahead_dispatches, around.read, around.gpu_bytes, around.image_page,
	    per_frame(draws_here + dispatches_here),
	    per_frame(draws_here), per_frame(dispatches_here), per_frame(Take(g_execute_resolve.revalidation_ns)),
	    per_frame(draws_ahead + dispatches_ahead), per_frame(draws_ahead), per_frame(dispatches_ahead)));
}

struct RenderExecutor::RenderTargetMemo {
	struct MetadataEpoch {
		GuestRange range;
		uint64_t   epoch = 0;
	};

	uint64_t                                                   context_id   = 0;
	uint32_t                                                   mrt_mask     = 0;
	uint32_t                                                   target_mask  = 0;
	std::array<HW::RenderTarget, RENDER_COLOR_ATTACHMENTS_MAX> targets {};
	HW::DepthRenderTarget                                      depth {};
	HW::RenderControl                                          render_control {};
	std::array<float, 3>                                       depth_values {};
	uint8_t                                                    stencil_clear = 0;
	bool                                                       depth_wanted  = false;

	bool pending = false;
	bool                                                           valid                = false;
	uint64_t                                                       tick                 = 0;
	uint64_t                                                       image_set_epoch      = 0;
	uint64_t                                                       gpu_write_generation = 0;
	std::array<MetadataEpoch, RENDER_COLOR_ATTACHMENTS_MAX + 1>    metadata {};
	uint32_t                                                       metadata_count = 0;
	std::array<ImageLookupState, RENDER_COLOR_ATTACHMENTS_MAX + 2> images {};
	uint32_t                                                       image_count = 0;
	DrawTargets                                                    draw_targets;
	std::array<vk::ImageView, RENDER_COLOR_ATTACHMENTS_MAX>        color_views {};
	vk::ImageView                                                  depth_view = nullptr;
};

template <typename T>
static bool SameBytes(const T& a, const T& b) {
	static_assert(std::is_trivially_copyable_v<T>);
	return std::memcmp(&a, &b, sizeof(T)) == 0;
}

template <typename T>
static void CopyBytes(T& destination, const T& source) {
	static_assert(std::is_trivially_copyable_v<T>);
	std::memcpy(&destination, &source, sizeof(T));
}

void RenderExecutor::InvalidateRenderTargetMemo() noexcept {
	AdvanceDrawWindow();
	if (m_render_target_memo != nullptr) {
		m_render_target_memo->valid   = false;
		m_render_target_memo->pending = false;
	}
	m_render_targets_reused = false;
}

void RenderExecutor::CaptureRenderTargetKey(const HW::Context& hw, uint32_t mrt_mask) {
	if (m_render_target_memo == nullptr) {
		m_render_target_memo = {new RenderTargetMemo {},
		                        [](RenderTargetMemo* memo) { delete memo; }};
	}
	auto& memo   = *m_render_target_memo;
	memo.valid   = false;
	memo.pending = !graphics_debug_dump_enabled();
	if (!memo.pending) {
		return;
	}
	memo.context_id   = m_context_id;
	memo.mrt_mask     = mrt_mask;
	memo.target_mask  = hw.GetRenderTargetMask();
	for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
		if ((mrt_mask & (1u << slot)) != 0) {
			CopyBytes(memo.targets[slot], hw.GetRenderTarget(slot));
		}
	}
	CopyBytes(memo.depth, hw.GetDepthRenderTarget());
	CopyBytes(memo.render_control, hw.GetRenderControl());
	memo.depth_wanted  = DepthStencilTargetWanted(hw);
	memo.depth_values  = {hw.GetDepthClearValue(), hw.GetDepthBoundsMin(), hw.GetDepthBoundsMax()};
	memo.stencil_clear = hw.GetStencilClearValue();
}

bool RenderExecutor::RenderTargetMemoCurrent() {
	const auto& memo  = *m_render_target_memo;
	auto&       cache = m_context.GetTextureCache();
	if (memo.tick != m_context.GetCommandScheduler().CurrentTick() ||
	    memo.image_set_epoch != cache.ImageSetEpoch() ||
	    memo.gpu_write_generation != m_context.GetBufferCache().GpuWriteGeneration()) {
		return false;
	}
	for (uint32_t i = 0; i < memo.image_count; i++) {
		const auto& state = memo.images[i];
		const auto* image = cache.m_slot_images.try_get(state.id);
		if (image == nullptr || !image->registered || image->binding.needs_rebind ||
		    cache.HasPendingHtileClear(state.id, *image) ||
		    ImageLookupState::Of(state.id, *image) != state) {
			return false;
		}
	}
	auto& buffers = m_context.GetBufferCache();
	for (uint32_t i = 0; i < memo.metadata_count; i++) {
		const auto& metadata = memo.metadata[i];
		if (buffers.CpuDirtyEpoch(metadata.range.address, metadata.range.size) != metadata.epoch) {
			return false;
		}
	}
	return true;
}

bool RenderExecutor::TryReuseRenderTargets(const HW::Context& hw, uint32_t mrt_mask) {
	if (m_render_target_memo == nullptr || !m_render_target_memo->valid) {
		return false;
	}
	auto& memo = *m_render_target_memo;
	if (memo.mrt_mask != mrt_mask) {
		return false;
	}
	if (m_context_id == 0 || memo.context_id != m_context_id) {
		const float depth_clear = hw.GetDepthClearValue();
		if (memo.target_mask != hw.GetRenderTargetMask() ||
		    !SameBytes(memo.depth, hw.GetDepthRenderTarget()) ||
		    !SameBytes(memo.render_control, hw.GetRenderControl()) ||
		    memo.depth_wanted != DepthStencilTargetWanted(hw) ||
		    !SameBytes(memo.depth_values[0], depth_clear) ||
		    memo.stencil_clear != hw.GetStencilClearValue()) {
			return false;
		}
		for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
			if ((mrt_mask & (1u << slot)) != 0 &&
			    !SameBytes(memo.targets[slot], hw.GetRenderTarget(slot))) {
				return false;
			}
		}
		memo.context_id = m_context_id;
	}
	if (!RenderTargetMemoCurrent()) {
		return false;
	}
	auto& targets = memo.draw_targets;
	if (targets.depth.image_id) {
		ApplyDepthStencilTestState(hw, targets.depth);
	}
	m_draw_targets = &targets;
	for (uint32_t i = 0; i < targets.color_count; i++) {
		BindRenderTarget(targets.colors[i].image_id);
	}
	if (targets.depth.image_id) {
		BindRenderTarget(targets.depth.image_id);
	}
	return true;
}

void RenderExecutor::StoreRenderTargetMemo(const RenderColorInfo* colors, uint32_t color_count,
                                           const RenderDepthInfo& depth, const vk::ImageView* views,
                                           vk::ImageView depth_view, ImageId stencil) {
	auto& memo   = *m_render_target_memo;
	memo.pending = false;
	if (depth.depth_clear_enable || depth.load_clear_aspects || depth.stencil_clear_enable) {
		return;
	}
	auto& cache             = m_context.GetTextureCache();
	auto& buffers           = m_context.GetBufferCache();
	memo.metadata_count     = 0;
	memo.image_count        = 0;
	const auto add_metadata = [&](const ImageInfo& info) {
		if (info.metadata.kind == ImageMetadataKind::None || info.metadata.range.Empty()) {
			return true;
		}
		const auto range                     = info.metadata.range;
		memo.metadata[memo.metadata_count++] = {range,
		                                        buffers.CpuDirtyEpoch(range.address, range.size)};
		return true;
	};
	const auto add_image = [&](ImageId id) {
		memo.images[memo.image_count++] = ImageLookupState::Of(id, cache.m_slot_images[id]);
	};
	for (uint32_t i = 0; i < color_count; i++) {
		if (!add_metadata(colors[i].desc.info)) {
			return;
		}
		add_image(colors[i].image_id);
		memo.draw_targets.colors[i] = colors[i];
		memo.color_views[i]         = views[i];
	}
	if (depth.image_id) {
		if (!add_metadata(depth.desc.info)) {
			return;
		}
		add_image(depth.image_id);
		if (stencil) {
			add_image(stencil);
		}
	}
	memo.draw_targets.color_count = color_count;
	memo.draw_targets.depth       = depth;
	memo.depth_view               = depth_view;
	memo.tick                 = m_context.GetCommandScheduler().CurrentTick();
	memo.image_set_epoch      = cache.ImageSetEpoch();
	memo.gpu_write_generation = buffers.GpuWriteGeneration();
	memo.valid                = true;
}

static void ResetDrawRenderState(DrawRenderState& state, bool tessellation_stages) {
	state.mrt_mask                 = 0;
	state.topology                 = vk::PrimitiveTopology::ePointList;
	state.primitive_restart_enable = false;
	state.ps_active                = false;
	ValueInitialize(state.vertex_info[0]);
	if (tessellation_stages) {
		ValueInitialize(state.vertex_info[1]);
		ValueInitialize(state.vertex_info[2]);
	}
	ValueInitialize(state.ps_input_info);
	state.indirect_offsets = {};
	state.indirect_draw    = false;
}

DrawRenderState& RenderExecutor::AcquireDrawRenderState(bool tessellation, bool& shaders_resolved,
                                                        const ShaderIndirectOffsets& indirect_offsets,
                                                        bool indirect_draw) {
	m_resolved_reads = nullptr;
	auto* resolved   = std::exchange(m_resolved_draw, nullptr);
	shaders_resolved = false;
	if (resolved == nullptr) {
		m_execute_cause = MissingAheadCause();
		if (m_execute_cause == ExecuteCause::Revalidation) Bump(g_execute_resolve.refused[0][ShapeRefusal]);
	} else if (resolved->compute_module != nullptr ||
	           !(resolved->storage.state.indirect_offsets == indirect_offsets) ||
	           resolved->storage.state.indirect_draw != indirect_draw) {
		Bump(g_execute_resolve.refused[0][ShapeRefusal]);
		m_execute_cause = ExecuteCause::Revalidation;
	} else if (RevalidateAhead(*resolved, false)) {
		shaders_resolved = true;
	} else {
		m_execute_cause = ExecuteCause::Revalidation;
	}
	m_ahead_taken = m_ahead_taken || m_ahead_present;
#if defined(ANYPS5_KYTY)
	if (shaders_resolved) {
		if (const auto words = resolved->programs.reads.DeferredWords(); words != 0) NoteFlatDefer(words, 0);
	}
#endif
	m_draw_resource_key =
	    shaders_resolved && !resolved->programs.refreshed_words ? resolved->resource_key : 0;
	m_resolved_programs = shaders_resolved ? &resolved->programs : nullptr;
	if (shaders_resolved) {
		m_resolved_reads = &resolved->programs.reads;
		return resolved->storage.state;
	}
	if (m_draw_state == nullptr) {
		m_draw_state = {new DrawRenderStorage {},
		                [](DrawRenderStorage* storage) { delete storage; }};
	} else {
		ResetDrawRenderState(m_draw_state->state, m_draw_state->tessellation_stages_written);
	}
	m_draw_state->tessellation_stages_written = tessellation;
	return m_draw_state->state;
}

#if defined(ANYPS5_KYTY)
void RenderExecutor::PreparePackedTargets(CommandBuffer& buffer, PreparedBindings& pixel,
                                          const ShaderPixelInputInfo& info) {
	auto& cache = m_context.GetTextureCache();
	pixel.packed_targets.clear();
	for (uint32_t export_index = 0; export_index < 8u; export_index++) {
		if ((info.target_packed_blend_mask & (1u << export_index)) == 0u) continue;
		const auto slot   = ShaderPixelExportTarget(info.target_shader_mask, export_index);
		const auto colors = std::span {m_draw_targets->colors, m_draw_targets->color_count};
		const auto found  = std::ranges::find(colors, slot, &RenderColorInfo::target_slot);
		if (found == colors.end()) {
			EXIT("packed UNorm render target %u of export %u is not bound\n", slot, export_index);
		}
		auto& image = cache.GetImage(found->image_id);
		if (image.binding.is_bound) {
			EXIT("packed UNorm render target %u is also a shader resource of its draw\n", slot);
		}
		auto view_info = found->desc.view_info;
		if (found->desc.info.samples != 1u || found->desc.info.IsVolume() ||
		    view_info.level_count != 1u || view_info.layer_count != 1u ||
		    view_info.format != vk::Format::eR32Uint) {
			EXIT("unsupported packed UNorm render target %u: samples=%u volume=%u levels=%u layers=%u "
			     "format=%d\n",
			     slot, found->desc.info.samples, static_cast<uint32_t>(found->desc.info.IsVolume()),
			     view_info.level_count, view_info.layer_count, static_cast<int>(view_info.format));
		}
		(void)cache.FindRenderTarget(found->image_id, found->desc);
		view_info.type    = vk::ImageViewType::e2D;
		view_info.mapping = {};
		view_info.min_lod = 0;
		view_info.usage   = vk::ImageUsageFlagBits::eStorage;
		const auto view   = image.FindView(view_info);
		EXIT_IF(view == nullptr);
		BindImage(found->image_id, true);
		image.Transit(vk::ImageLayout::eGeneral,
		              vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
		              ImageSubresourceRange {view_info.base_level, 1u, view_info.base_layer, 1u},
		              buffer.Handle());
		pixel.packed_targets.push_back({nullptr, view, vk::ImageLayout::eGeneral});
		m_packed_target_slots |= 1u << slot;
	}
}
#endif

RenderState RenderExecutor::AcquireRenderTargets(CommandBuffer& buffer, RenderColorInfo* colors,
                                                 uint32_t color_count, RenderDepthInfo& depth,
                                                 vk::ImageAspectFlags& feedback_aspects,
                                                 std::span<PreparedBindings* const> stages) {
	EXIT_IF(colors == nullptr || color_count > RENDER_COLOR_ATTACHMENTS_MAX);
	feedback_aspects = {};
	auto&       cache = m_context.GetTextureCache();
	const RenderTargetMemo* memo = nullptr;
	if (m_render_targets_reused && m_render_target_memo->valid &&
	    m_render_target_memo->draw_targets.color_count == color_count &&
	    m_render_target_memo->draw_targets.depth.image_id == depth.image_id &&
	    RenderTargetMemoCurrent()) {
		memo = m_render_target_memo.get();
		for (uint32_t i = 0; i < color_count && memo != nullptr; i++) {
			if (memo->draw_targets.colors[i].image_id != colors[i].image_id) {
				memo = nullptr;
			}
		}
	}
	if (m_render_targets_reused && memo == nullptr) {
		m_render_target_memo->valid = false;
	}
	const bool store =
	    memo == nullptr && m_render_target_memo != nullptr && m_render_target_memo->pending;
	std::array<vk::ImageView, RENDER_COLOR_ATTACHMENTS_MAX> color_views {};
	vk::ImageView                                           depth_view = nullptr;
	ImageId                                                 stencil_id {};
	RenderState state {};
	state.width                 = std::numeric_limits<uint32_t>::max();
	state.height                = std::numeric_limits<uint32_t>::max();
	state.num_layers            = std::numeric_limits<uint32_t>::max();
	state.num_color_attachments = 0;
	for (uint32_t i = 0; i < color_count; i++) {
		auto& target = colors[i];
		EXIT_IF(!target.image_id);
		const auto image_view = memo != nullptr
		                            ? memo->color_views[i]
		                            : cache.FindRenderTarget(target.image_id, target.desc);
		color_views[i]        = image_view;
		auto&      image      = cache.GetImage(target.image_id);
		EXIT_IF(image.backing.samples != target.desc.info.samples || image_view == nullptr);
#if defined(ANYPS5_KYTY)
		if ((m_packed_target_slots & (1u << target.target_slot)) != 0u) {
			const auto extent           = target.Extent();
			state.width                 = std::min(state.width, extent.width);
			state.height                = std::min(state.height, extent.height);
			state.num_layers            = std::min(state.num_layers, target.desc.view_info.layer_count);
			state.num_color_attachments = std::max(state.num_color_attachments, target.target_slot + 1);
			continue;
		}
#endif
		const auto& view   = target.desc.view_info;
		const auto  layout = image.binding.is_bound ? vk::ImageLayout::eGeneral
		                                            : image.PreferredLayout(vk::ImageLayout::eColorAttachmentOptimal);
		image.binding.attachment_layout      = layout;
		image.binding.attachment_host_layout = layout;
		image.binding.attachment_access =
		    vk::AccessFlagBits2::eColorAttachmentRead | vk::AccessFlagBits2::eColorAttachmentWrite;
		image.Transit(layout, image.binding.attachment_access,
		              ImageSubresourceRange {view.base_level, view.level_count, view.base_layer,
		                                     view.layer_count},
		              buffer.Handle());
		const auto extent       = target.Extent();
		state.width             = std::min(state.width, extent.width);
		state.height            = std::min(state.height, extent.height);
		state.num_layers        = std::min(state.num_layers, view.layer_count);
		state.num_color_attachments = std::max(state.num_color_attachments, target.target_slot + 1);
		auto& attachment            = state.color_attachments[target.target_slot];
		attachment.image_view   = image_view;
		attachment.image_layout = layout;
	}
	if (depth.image_id) {
		const auto image_view =
		    memo != nullptr ? memo->depth_view
		                    : cache.FindDepthTarget(depth.image_id, depth.desc, &stencil_id,
		                                            {depth.depth_clear_value, depth.stencil_clear_value});
		depth_view = image_view;
		const auto& metadata = depth.desc.info.metadata;
		auto clear_view = depth.desc.view_info;
		clear_view.layer_count = std::min(clear_view.layer_count, state.num_layers);
		const bool meta_clear =
		    memo == nullptr && metadata.kind == ImageMetadataKind::Htile &&
		    cache.IsMetaCleared(metadata.range.address, clear_view.base_layer, clear_view.layer_count);
		const auto set_clear_aspects = [&](bool clear_meta) {
			depth.load_clear_aspects = {};
			if (depth.depth_clear_enable || clear_meta)
				depth.load_clear_aspects |= vk::ImageAspectFlagBits::eDepth;
			if (depth.stencil_clear_enable || (clear_meta && metadata.stencil_compressed))
				depth.load_clear_aspects |= vk::ImageAspectFlagBits::eStencil;
		};
		if (memo == nullptr) {
			set_clear_aspects(meta_clear);
		}
		EXIT_IF(image_view == nullptr ||
		        cache.GetImage(depth.image_id).backing.samples != depth.desc.info.samples);
		const auto draw_writes = depth.AttachmentWriteAspects();
		const bool feedback_loops = m_context.GetGraphics().attachment_feedback_loop_enabled;
		vk::ImageAspectFlags sampled_aspects;
		for (auto* stage: stages) {
			for (auto& binding: stage->images) {
				if (binding.image_id != depth.image_id ||
				    binding.desc.type != TextureCache::BindingType::Texture) continue;
				const auto& views = cache.GetImage(depth.image_id).views;
				const auto  native =
				    std::ranges::find(views, binding.image_view, &CachedImageView::view);
				EXIT_IF(native == views.end());
				const auto info     = native->info;
				const auto feedback = DepthFeedbackAspects(draw_writes, depth.desc.view_info, info);
				if (feedback && !feedback_loops) {
					static std::atomic_bool logged = false;
					if (!logged.exchange(true, std::memory_order_relaxed)) {
						std::printf("depth attachment feedback loop is not supported by the host: "
						            "draws sample a pre-draw copy of the depth target\n");
					}
					std::vector<ImageViewInfo> mip_infos;
					for (const auto mip_view: binding.mip_views) {
						const auto found =
						    std::ranges::find(views, mip_view, &CachedImageView::view);
						EXIT_IF(found == views.end());
						mip_infos.push_back(found->info);
					}
					const auto copy_id = cache.CopyDepthForFeedback(
					    depth.image_id,
					    {info.base_level, info.level_count, info.base_layer, info.layer_count},
					    info.aspect);
					auto& copy           = cache.GetImage(copy_id);
					binding.image_id     = copy_id;
					binding.image_serial = copy.serial;
					binding.image_view   = copy.FindView(info);
					for (size_t i = 0; i < mip_infos.size(); i++) {
						binding.mip_views[i] = copy.FindView(mip_infos[i]);
					}
					continue;
				}
				sampled_aspects |= info.aspect;
				feedback_aspects |= feedback;
			}
			const auto table_element = [&](const TextureBinding& binding) {
				if (binding.image_id != depth.image_id ||
				    binding.desc.type != TextureCache::BindingType::Texture) return;
				const auto& views = cache.GetImage(depth.image_id).views;
				const auto  native =
				    std::ranges::find(views, binding.image_view, &CachedImageView::view);
				EXIT_IF(native == views.end());
				const auto feedback =
				    DepthFeedbackAspects(draw_writes, depth.desc.view_info, native->info);
				if (feedback && !feedback_loops) {
					static std::atomic_bool logged = false;
					if (!logged.exchange(true, std::memory_order_relaxed)) {
						std::printf("depth attachment feedback loop is not supported by the host: a "
						            "bindless table element samples the depth target its draw writes\n");
					}
				}
				sampled_aspects |= native->info.aspect;
				feedback_aspects |= feedback;
			};
			if (stage->tables_reused) {
				const auto& table_state = *static_cast<const TableBindingState*>(stage->table_state);
				for (const auto index: stage->table_visits) {
					table_element(table_state.elements[index].resolution->texture);
				}
			} else {
				for (const auto* binding: stage->table_images) {
					table_element(*binding);
				}
			}
		}
		if (meta_clear && !cache.ConsumeHtileClear(depth.image_id, clear_view)) {
			set_clear_aspects(false);
		}
		auto& image = cache.GetImage(depth.image_id);
		auto layout = depth_attachment_layout(depth);
		if (sampled_aspects & ~DepthReadableAspects(layout)) {
			layout = m_context.GetGraphics().attachment_feedback_loop_enabled
			             ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
			             : vk::ImageLayout::eGeneral;
		}
		const auto host_layout = sampled_aspects ? layout : image.PreferredLayout(layout);
		const auto access = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
		                    vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
		image.binding.attachment_layout      = layout;
		image.binding.attachment_host_layout = host_layout;
		image.binding.attachment_access      = access;
		const auto& view                = depth.desc.view_info;
		image.Transit(host_layout, access,
		              ImageSubresourceRange {view.base_level, view.level_count, view.base_layer,
		                                     view.layer_count},
		              buffer.Handle());
		state.width               = std::min(state.width, depth.desc.info.extent.width);
		state.height              = std::min(state.height, depth.desc.info.extent.height);
		state.num_layers          = std::min(state.num_layers, view.layer_count);
		const auto aspects        = ImageViewOps::DepthAspectMask(depth.desc.view_info.format);
		auto&      attachment     = state.depth_stencil_attachment;
		attachment.image_view     = image_view;
		attachment.image_layout   = host_layout;
		attachment.clear_value[0] = std::bit_cast<uint32_t>(depth.depth_clear_value);
		attachment.clear_value[1] = depth.stencil_clear_value;
		attachment.has_depth      = static_cast<bool>(aspects & vk::ImageAspectFlagBits::eDepth);
		attachment.depth_clear =
		    static_cast<bool>(depth.load_clear_aspects & vk::ImageAspectFlagBits::eDepth);
		attachment.has_stencil    = static_cast<bool>(aspects & vk::ImageAspectFlagBits::eStencil);
		attachment.stencil_clear =
		    static_cast<bool>(depth.load_clear_aspects & vk::ImageAspectFlagBits::eStencil);
	}
	if (color_count == 0 && !depth.image_id) {
		const auto& limits = buffer.GetGraphics().GetPhysicalDeviceProperties().limits;
		state.width        = limits.maxFramebufferWidth;
		state.height       = limits.maxFramebufferHeight;
	}
	if (state.num_layers == std::numeric_limits<uint32_t>::max()) {
		state.num_layers = 1;
	}
	EXIT_IF(state.width == 0 || state.height == 0 || state.num_layers == 0 ||
	        state.width == std::numeric_limits<uint32_t>::max() ||
	        state.height == std::numeric_limits<uint32_t>::max());
	if (store) {
		StoreRenderTargetMemo(colors, color_count, depth, color_views.data(), depth_view,
		                      stencil_id);
	}
	m_targets_from_memo = memo != nullptr;
	return state;
}

bool RenderExecutor::TakeTemplateTargets(const DrawTemplate& found) {
	if (!m_render_targets_reused || m_render_target_memo == nullptr || !m_render_target_memo->valid) {
		return false;
	}
	const auto& memo  = *m_render_target_memo;
	auto&       cache = m_context.GetTextureCache();
	if (memo.tick != m_context.GetCommandScheduler().CurrentTick() ||
	    memo.image_set_epoch != cache.ImageSetEpoch() ||
	    memo.gpu_write_generation != m_context.GetBufferCache().GpuWriteGeneration()) {
		return false;
	}
	const auto& targets = memo.draw_targets;
	const auto  count   = targets.color_count + (targets.depth.image_id ? 1u : 0u);
	if (found.target_count != count) {
		return false;
	}
	for (uint32_t i = 0; i < targets.color_count; i++) {
		const auto& target = targets.colors[i];
		if (found.target_images[i] != target.image_id.index ||
		    cache.ImageVersion(target.image_id) != found.target_versions[i] ||
		    found.rendering.color_attachments[target.target_slot].image_view != memo.color_views[i]) {
			return false;
		}
	}
	if (targets.depth.image_id) {
		const auto i = targets.color_count;
		if (found.target_images[i] != targets.depth.image_id.index ||
		    cache.ImageVersion(targets.depth.image_id) != found.target_versions[i] ||
		    found.rendering.depth_stencil_attachment.image_view != memo.depth_view) {
			return false;
		}
	}
	const auto take = [&](ImageId id, uint32_t i, vk::ImageLayout host_layout) {
		auto& image                     = cache.GetImage(id);
		image.binding.attachment_layout      = found.target_layouts[i];
		image.binding.attachment_host_layout = host_layout;
		image.binding.attachment_access = found.target_access[i];
		image.write_count++;
		image.ContentChanged();
		image.NotifyDepthCopies();
	};
	for (uint32_t i = 0; i < targets.color_count; i++) {
		const auto& target = targets.colors[i];
		take(target.image_id, i, found.rendering.color_attachments[target.target_slot].image_layout);
	}
	if (targets.depth.image_id) {
		take(targets.depth.image_id, targets.color_count, found.rendering.depth_stencil_attachment.image_layout);
	}
	return true;
}

void RenderExecutor::StoreTemplateTargets(DrawTemplate& stored, const RenderState& rendering,
                                          vk::ImageAspectFlags feedback_aspects) {
	auto&       cache   = m_context.GetTextureCache();
	const auto& targets = *m_draw_targets;
	uint32_t    count   = 0;

	const auto add = [&](ImageId id) {
		const auto& image             = cache.GetImage(id);
		stored.target_images[count]   = id.index;
		stored.target_versions[count] = cache.ImageVersion(id);
		stored.target_layouts[count]  = image.binding.attachment_layout;
		stored.target_access[count]   = image.binding.attachment_access;
		count++;
	};
	for (uint32_t i = 0; i < targets.color_count; i++) {
		add(targets.colors[i].image_id);
	}
	if (targets.depth.image_id) {
		add(targets.depth.image_id);
	}
	stored.target_count     = count;
	stored.rendering        = rendering;
	stored.feedback_aspects = feedback_aspects;
	stored.targets_valid    = true;
}

enum class CbColorMode : uint8_t {
	Disable            = 0,
	Normal             = 1,
	EliminateFastClear = 2,
	Resolve            = 3,
	FmaskDecompress    = 5,
	DccDecompress      = 6,
};

bool RenderExecutor::ConsumeMetadataColorOperation(CommandBuffer& buffer) {
	const auto& ctx  = buffer.GetRegisters();
	const auto  mode = ctx.GetColorControl().mode;
	if (mode == static_cast<uint8_t>(CbColorMode::EliminateFastClear)) {
		RenderColorInfo target {};
		ResolveRenderColorTarget(buffer, target, 0, true);
		return true;
	}
	return mode == static_cast<uint8_t>(CbColorMode::FmaskDecompress) ||
	       mode == static_cast<uint8_t>(CbColorMode::DccDecompress);
}

struct DrawEmitInfo {
	int32_t          vertex_offset  = 0;
	uint32_t         first_instance = 0;
	DrawIndirectArgs indirect;
};

struct MeshTaskParams {
	vk::DeviceAddress records        = 0;
	vk::DeviceAddress index_address  = 0;
	uint32_t          stride         = 0;
	uint32_t          index_size     = 0;
	uint32_t          index_limit    = 0;
	uint32_t          primitive_size = 0;
	uint32_t          group_step     = 0;
	uint32_t          max_groups     = 0;
	uint32_t          max_instances  = 0;
	uint32_t          max_total      = 0;
};

struct PreparedIndexBuffer {
	vk::Buffer     buffer = nullptr;
	vk::DeviceSize offset = 0;
	vk::IndexType  type   = vk::IndexType::eUint16;
};

static uint64_t VertexBufferDescriptorSize(int binding, const ShaderVertexInputInfo& info) {
	const auto& buffer = info.buffers[binding];
	if (buffer.stride != 0 || buffer.num_records == 0) {
		return static_cast<uint64_t>(buffer.stride) * buffer.num_records;
	}

	uint64_t size = 0;
	for (int i = 0; i < info.resources_num; i++) {
		if (info.resources_dst[i].buffer_index != binding) {
			continue;
		}
		const auto& resource = info.resources[i];
		const uint64_t extent = resource.OutOfBounds() == 2
		                            ? resource.Base48() - buffer.addr +
		                                  ShaderRecompiler::Format::GetFormatInfo(resource.Format()).byte_size
		                            : buffer.num_records;
		size = std::max(size, extent);
	}
	return size;
}

struct VertexBufferRange {
	uint64_t base_address;
	uint64_t requested_end;
	uint64_t acquired_end;
	Buffer*  buffer;
	uint64_t offset;

	[[nodiscard]] uint64_t RequestedSize() const { return requested_end - base_address; }
};

static void AcquireVertexBuffers(CommandBuffer& buffer, const ShaderVertexInputInfo& vs_input_info,
                                 PreparedVertexBuffers& prepared) {
	EXIT_IF(vs_input_info.buffers_num < 0 ||
	        vs_input_info.buffers_num > ShaderVertexInputInfo::RES_MAX);

	std::array<uint64_t, ShaderVertexInputInfo::RES_MAX>          sizes;
	std::array<VertexBufferRange, ShaderVertexInputInfo::RES_MAX> ranges;
	uint32_t                                                      range_count = 0;
	for (int i = 0; i < vs_input_info.buffers_num; i++) {
		const auto& vertex = vs_input_info.buffers[i];
		const auto  size   = VertexBufferDescriptorSize(i, vs_input_info);
		sizes[i]           = size;
		if (size == 0) {
			continue;
		}
		if (vertex.addr == 0 || size > UINT64_MAX - vertex.addr) {
			EXIT("invalid vertex buffer range: addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
			     vertex.addr, size);
		}
		ranges[range_count++] = {.base_address = vertex.addr, .requested_end = vertex.addr + size};
	}

	std::sort(ranges.begin(), ranges.begin() + range_count,
	          [](const VertexBufferRange& left, const VertexBufferRange& right) {
		          return left.base_address < right.base_address;
	          });

	uint32_t merged_count = 0;
	for (uint32_t i = 0; i < range_count; i++) {
		const auto& range = ranges[i];
		if (merged_count != 0 && ranges[merged_count - 1].requested_end >= range.base_address) {
			auto& merged         = ranges[merged_count - 1];
			merged.requested_end = std::max(merged.requested_end, range.requested_end);
			continue;
		}
		ranges[merged_count++] = range;
	}
	const auto merged_ranges = std::span(ranges).first(merged_count);

	auto& cache = buffer.GetContext().GetBufferCache();
	for (auto& range: merged_ranges) {
		const auto size =
		    Libs::LibKernel::Memory::ClampRangeSize(range.base_address, range.RequestedSize());
		range.acquired_end = range.base_address + size;
		std::tie(range.buffer, range.offset) = cache.ObtainRange(range.base_address, size, false);
	}

	prepared.count         = static_cast<uint32_t>(vs_input_info.buffers_num);
	vk::Buffer null_buffer = nullptr;
	for (int i = 0; i < vs_input_info.buffers_num; i++) {
		const auto& vertex = vs_input_info.buffers[i];
		const auto  size   = sizes[i];
		if (size == 0) {
			if (null_buffer == nullptr) {
				null_buffer = cache.GetNullBuffer().Handle();
			}
			prepared.buffers[i] = null_buffer;
			prepared.offsets[i] = 0;
			prepared.sizes[i]   = 0;
			continue;
		}

		const auto range = std::ranges::find_if(merged_ranges, [&](const VertexBufferRange& value) {
			return vertex.addr >= value.base_address && vertex.addr < value.acquired_end;
		});
		if (range == merged_ranges.end()) {
			EXIT("vertex buffer address is outside the acquired range: addr=0x%016" PRIx64 "\n",
			     vertex.addr);
		}

		prepared.buffers[i] = range->buffer->Handle();
		prepared.offsets[i] = range->offset + vertex.addr - range->base_address;
		prepared.sizes[i]   = std::min(size, range->acquired_end - vertex.addr);
	}
}

uint32_t RenderExecutor::AncillaryPrimitiveType(const HW::UserConfig& ucfg, const DrawRenderState& state,
                                                bool mesh_active) {
	if (mesh_active) {
		return state.vertex_info[0].mesh.output_primitive_size - 1u;
	}
	const auto type = ucfg.GetPrimType();
	if (Prospero::IsRectList(type)) {
		return 3u;
	}
	if (type == Prospero::PrimitiveType::kPatch) {
		const auto topology = state.VertexStages().back().tess.output_topology;
		return topology >= 2u ? 2u : topology;
	}
	switch (type) {
		case Prospero::PrimitiveType::kPointList: return 0u;
		case Prospero::PrimitiveType::kLineList:
		case Prospero::PrimitiveType::kLineStrip:
		case Prospero::PrimitiveType::kLineListAdjacency:
		case Prospero::PrimitiveType::kLineStripAdjacency:
		case Prospero::PrimitiveType::kLineLoop: return 1u;
		default: return 2u;
	}
}

bool RenderExecutor::VertexBuffersMayReadOcclusion(const ShaderVertexInputInfo& vs_input_info) const {
	if (vs_input_info.buffers_num < 0 || vs_input_info.buffers_num > ShaderVertexInputInfo::RES_MAX) {
		return true;
	}
	const auto& occlusion = m_context.GetOcclusionQueries();
	for (int i = 0; i < vs_input_info.buffers_num; i++) {
		const auto& vertex = vs_input_info.buffers[i];
		const auto  size   = VertexBufferDescriptorSize(i, vs_input_info);
		if (size == 0) {
			continue;
		}
		if (vertex.addr == 0 || size > UINT64_MAX - vertex.addr) {
			return true;
		}
		const auto clamped = Libs::LibKernel::Memory::ClampRangeSize(vertex.addr, size);
		if (clamped != 0 && occlusion.MayPrepareRead(vertex.addr, clamped)) {
			return true;
		}
	}
	return false;
}

void RenderExecutor::AcquireDrawVertexBuffers(CommandBuffer& buffer, const ShaderVertexInputInfo& vs_input_info,
                                              PreparedVertexBuffers& prepared) {
	AcquireVertexBuffers(buffer, vs_input_info, prepared);
}

static bool GetDrawTopology(const HW::UserConfig& ucfg, vk::PrimitiveTopology& topology) {

	topology = vk::PrimitiveTopology::ePointList;

	switch (ucfg.GetPrimType()) {
		case Prospero::PrimitiveType::kNone: return false;
		case Prospero::PrimitiveType::kPointList:
			topology = vk::PrimitiveTopology::ePointList;
			break;
		case Prospero::PrimitiveType::kLineList: topology = vk::PrimitiveTopology::eLineList; break;
		case Prospero::PrimitiveType::kLineStrip:
			topology = vk::PrimitiveTopology::eLineStrip;
			break;
		case Prospero::PrimitiveType::kTriList:
			topology = vk::PrimitiveTopology::eTriangleList;
			break;
		case Prospero::PrimitiveType::kTriFan:
		case Prospero::PrimitiveType::kPolygon:
			topology = vk::PrimitiveTopology::eTriangleFan;
			break;
		case Prospero::PrimitiveType::kTriStrip:
			topology = vk::PrimitiveTopology::eTriangleStrip;
			break;
		case Prospero::PrimitiveType::kPatch:
			if (!Config::TessellationEnabled()) return false;
			[[fallthrough]];
		case Prospero::PrimitiveType::kRectList:
		case Prospero::PrimitiveType::kRectListLegacy:
			topology = vk::PrimitiveTopology::ePatchList;
			break;
		case Prospero::PrimitiveType::kQuadListLegacy:
			topology = vk::PrimitiveTopology::eTriangleFan;
			break;
		default: {
			static std::atomic_bool logged = false;
			if (!logged.exchange(true, std::memory_order_relaxed)) {
				std::printf("Skipping draw with unknown primitive type: %u\n",
				            static_cast<uint32_t>(ucfg.GetPrimType()));
			}
			return false;
		}
	}

	return true;
}

static bool ResolvePrimitiveRestart(const CommandBuffer& buffer,
                                    const DrawIndexBufferSource& source) {
	const auto control = buffer.GetUserConfig().GetPrimitiveResetControl();
	EXIT_NOT_IMPLEMENTED((control & ~0x3u) != 0);
	if ((control & 0x1u) == 0) {
		return false;
	}
	switch (buffer.GetUserConfig().GetPrimType()) {
		case Prospero::PrimitiveType::kLineStrip:
		case Prospero::PrimitiveType::kTriFan:
		case Prospero::PrimitiveType::kTriStrip: break;
		default: return false;
	}

	const auto element_size = source.guest_element_size;
	const auto index_mask   = UINT32_MAX >> ((4 - element_size) * 8);
	const auto reset_index  = buffer.GetRegisters().GetPrimitiveResetIndex();
	if ((control & 0x2u) != 0 && (reset_index & ~index_mask) != 0) {
		return false;
	}
	const auto restart_index = reset_index & index_mask;
	if (restart_index == index_mask) {
		return true;
	}

	EXIT_NOT_IMPLEMENTED(source.address == 0);
	const auto* indices = reinterpret_cast<const uint8_t*>(source.address);
	for (uint64_t offset = 0; offset < source.size; offset += element_size) {
		uint32_t index = 0;
		std::memcpy(&index, indices + offset, element_size);
		EXIT_NOT_IMPLEMENTED(index == restart_index);
	}
	return false;
}

RenderExecutor::ResolvedDraw* RenderExecutor::ResolveDrawAhead(
    const HW::Context& context, const HW::UserConfig& user_config, const HW::Shader& shaders,
    const ShaderIndirectOffsets& indirect_offsets, bool indirect_draw, uint64_t context_id,
    uint64_t user_config_id) {
	if (!DrawHasValidVertexShader(shaders)) {
		return nullptr;
	}
	auto& draw = NextResolvedDraw();
	draw.state.store(ResolvedDraw::Ready, std::memory_order_relaxed);
	if (!ResolveDrawPrograms(draw, context, user_config, shaders, indirect_offsets, indirect_draw, context_id,
	                         user_config_id)) {
		NoteAheadRefusal(false, draw.programs.reads.Refusal());
		draw.ReleaseLargeReadLog();
		return nullptr;
	}
	draw.busy.store(true, std::memory_order_relaxed);
	return &draw;
}

RenderExecutor::ResolvedDraw& RenderExecutor::NextResolvedDraw() {
	if (m_resolved_ring == nullptr) {
		m_resolved_ring = {new ResolvedDrawRing {}, [](ResolvedDrawRing* ring) { delete ring; }};
	}
	auto& ring = *m_resolved_ring;
	auto& draw = ring.draws[ring.next];
	for (Common::SpinWait wait; draw.busy.load(std::memory_order_acquire);) {
		if (!wait.Spin()) {
			std::this_thread::yield();
		}
	}
	ring.next = (ring.next + 1) % ResolvedDrawRing::Size;
	return draw;
}

bool RenderExecutor::ResolveDrawPrograms(ResolvedDraw& draw, const HW::Context& context,
                                         const HW::UserConfig& user_config, const HW::Shader& shaders,
                                         const ShaderIndirectOffsets& indirect_offsets, bool indirect_draw,
                                         uint64_t context_id, uint64_t user_config_id) {
	draw.compute_module = nullptr;
	auto& state         = draw.storage.state;
	ResetDrawRenderState(state, draw.storage.tessellation_stages_written);
	draw.storage.tessellation_stages_written =
	    user_config.GetPrimType() == Prospero::PrimitiveType::kPatch;
	state.indirect_offsets = indirect_offsets;
	state.indirect_draw    = indirect_draw;
	draw.programs.Reset();
	if (!m_context.GetPipelineCache().GetGraphicsProgramsAhead(context, user_config, shaders, state,
	                                                          draw.programs) ||
	    draw.programs.reads.Failed() || state.vertex_info[0].stage.module == nullptr) {
		return false;
	}
#if defined(ANYPS5_KYTY)
	if (m_context.GetPipelineCache().PreparesGraphicsLibraries()) {
		m_context.GetPipelineCache().PrepareGraphicsLibraries(context, user_config, state);
	}
#endif
	draw.resource_key = 0;
	if (DrawTemplatesEnabled()) {
		std::array<const ShaderStageRuntime*, 4> stages {};
		uint32_t                                 stage_count = 0;
		for (const auto& stage: state.VertexStages()) {
			stages[stage_count++] = &stage.stage;
		}
		if (state.ps_active) {
			stages[stage_count++] = &state.ps_input_info.stage;
		}
		if (std::ranges::all_of(std::span {stages.data(), stage_count},
		                        [](const ShaderStageRuntime* stage) { return static_cast<bool>(*stage); })) {
			draw.resource_key = DrawResourceKey({stages.data(), stage_count});
		}
		if (draw.resource_key != 0 && DrawStateTemplatesEnabled()) {
			thread_local uint64_t context_key_id = 0, context_key = 0, user_config_key_id = 0, user_config_key = 0;
			if (context_id == 0 || context_id != context_key_id) {
				context_key    = DrawContextKey(context);
				context_key_id = context_id;
			}
			if (user_config_id == 0 || user_config_id != user_config_key_id) {
				user_config_key    = DrawUserConfigKey(user_config);
				user_config_key_id = user_config_id;
			}
			draw.resource_key =
			    DrawStateKey(draw.resource_key, context_key, user_config_key, shaders, state.vertex_info[0]);
		}
	}
	return true;
}

namespace {
void DirectDispatchInput(ShaderComputeInputInfo& compute, const HW::CsStageRegisters& cs, const uint32_t (&groups)[3],
                         uint32_t mode, bool async_compute) {
	ValueInitialize(compute);
	compute.async_compute              = async_compute;
	compute.dispatch_thread_dimensions = (mode & (1u << 5u)) != 0;
	const uint32_t group_sizes[]       = {cs.num_thread_x, cs.num_thread_y, cs.num_thread_z};
	for (uint32_t axis = 0; axis < 3u; ++axis) {
		const auto size = compute.dispatch_thread_dimensions ? std::max(group_sizes[axis], 1u) : 1u;
		compute.workgroup_counts[axis] = groups[axis] / size + (groups[axis] % size != 0u);
	}
}

void IndirectDispatchInput(ShaderComputeInputInfo& compute, uint32_t mode, uint64_t args_addr, bool async_compute) {
	ValueInitialize(compute);
	compute.async_compute = async_compute;
	if ((mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0) {
		compute.dispatch_thread_dimensions = true;
		compute.dispatch_indirect_threads  = true;
	} else {
		compute.indirect_args_address = args_addr;
	}
}
}

RenderExecutor::ResolvedDraw& RenderExecutor::TranslateScratch() {
	if (m_translate_scratch == nullptr) {
		m_translate_scratch = {new ResolvedDraw {}, [](ResolvedDraw* draw) { delete draw; }};
	}
	return *m_translate_scratch;
}

void RenderExecutor::TranslateDrawAhead(const HW::Context& context, const HW::UserConfig& user_config,
                                        const HW::Shader& shaders, const ShaderIndirectOffsets& indirect_offsets,
                                        bool indirect_draw) {
	if (!DrawHasValidVertexShader(shaders)) {
		return;
	}
	auto& draw                   = TranslateScratch();
	draw.programs.translate_only = true;
	(void)ResolveDrawPrograms(draw, context, user_config, shaders, indirect_offsets, indirect_draw, 0, 0);
	draw.ReleaseLargeReadLog();
}

void RenderExecutor::TranslateDispatchAhead(const HW::Shader& shaders, const uint32_t (&groups)[3], uint32_t mode,
                                            bool indirect, uint64_t args_addr, bool async_compute) {
	const auto& cs_regs = shaders.GetCs();
	if (cs_regs.cs_regs.data_addr == 0) {
		return;
	}
	auto& slot = TranslateScratch();
	slot.programs.Reset();
	slot.programs.translate_only = true;
	if (indirect) {
		IndirectDispatchInput(slot.compute, mode, args_addr, async_compute);
	} else {
		DirectDispatchInput(slot.compute, cs_regs.cs_regs, groups, mode, async_compute);
	}
	(void)m_context.GetPipelineCache().GetComputeProgramAhead(cs_regs, slot.compute, slot.programs);
	slot.ReleaseLargeReadLog();
}

RenderExecutor::ResolvedDraw* RenderExecutor::ResolveDispatchAhead(const HW::Context& context,
                                                                   const HW::Shader&  shaders,
                                                                   const uint32_t (&groups)[3],
                                                                   uint32_t mode,
                                                                   bool async_compute) {
	(void)context;
	const auto& cs_regs = shaders.GetCs();
	if (cs_regs.cs_regs.data_addr == 0) {
		return nullptr;
	}
	auto& slot = NextResolvedDraw();
	slot.state.store(ResolvedDraw::Ready, std::memory_order_relaxed);
	slot.programs.Reset();
	DirectDispatchInput(slot.compute, cs_regs.cs_regs, groups, mode, async_compute);
	slot.compute_module =
	    m_context.GetPipelineCache().GetComputeProgramAhead(cs_regs, slot.compute, slot.programs);
	if (slot.programs.reads.Failed() || slot.compute_module == nullptr) {
		slot.compute_module = nullptr;
		slot.resource_key   = 0;
		NoteAheadRefusal(true, slot.programs.reads.Refusal());
		slot.ReleaseLargeReadLog();
		return nullptr;
	}
	const ShaderStageRuntime* stage = &slot.compute.stage;
	slot.resource_key =
	    DrawTemplatesEnabled() && slot.compute.stage ? DrawResourceKey(std::span {&stage, 1}) : 0;
	slot.busy.store(true, std::memory_order_relaxed);
	return &slot;
}

RenderExecutor::ResolvedDraw* RenderExecutor::ResolveIndirectDispatchAhead(
    const HW::Context& context, const HW::Shader& shaders, uint32_t mode, uint64_t args_addr,
    bool async_compute) {
	(void)context;
	const auto& cs_regs = shaders.GetCs();
	if (cs_regs.cs_regs.data_addr == 0) {
		return nullptr;
	}
	auto& slot = NextResolvedDraw();
	slot.state.store(ResolvedDraw::Ready, std::memory_order_relaxed);
	slot.programs.Reset();
	IndirectDispatchInput(slot.compute, mode, args_addr, async_compute);
	slot.compute_module =
	    m_context.GetPipelineCache().GetComputeProgramAhead(cs_regs, slot.compute, slot.programs);
	if (slot.programs.reads.Failed() || slot.compute_module == nullptr) {
		slot.compute_module = nullptr;
		slot.resource_key   = 0;
		NoteAheadRefusal(true, slot.programs.reads.Refusal());
		slot.ReleaseLargeReadLog();
		return nullptr;
	}
	const ShaderStageRuntime* stage = &slot.compute.stage;
	slot.resource_key =
	    DrawTemplatesEnabled() && slot.compute.stage ? DrawResourceKey(std::span {&stage, 1}) : 0;
	slot.busy.store(true, std::memory_order_relaxed);
	return &slot;
}

bool RenderExecutor::TakeResolvedDispatch(ShaderComputeInputInfo& input_info,
                                          const ShaderModule*&    module) {
	m_resolved_reads        = nullptr;
	m_dispatch_resource_key = 0;
	auto* resolved          = std::exchange(m_resolved_draw, nullptr);
	if (resolved == nullptr) {
		m_execute_cause = MissingAheadCause();
		return false;
	}
	m_ahead_taken = true;
	if (resolved->compute_module == nullptr) {
		Bump(g_execute_resolve.refused[1][ShapeRefusal]);
		m_execute_cause = ExecuteCause::Revalidation;
		return false;
	}
	if (!RevalidateAhead(*resolved, true)) {
		m_execute_cause = ExecuteCause::Revalidation;
		return false;
	}
	if (!resolved->programs.AcquireDeferredHeap(m_context.GetImageHeap())) {
		m_execute_cause = ExecuteCause::Revalidation;
		return false;
	}
	Bump(g_execute_resolve.used[1]);
	if (resolved->programs.reads.ReadAroundGpuWrites()) Bump(g_execute_resolve.used_around[1]);
#if defined(ANYPS5_KYTY)
	if (const auto words = resolved->programs.reads.DeferredWords(); words != 0) {
		NoteFlatDefer(words, resolved->programs.reads.DeferredGpuWords());
	}
#endif
	m_dispatch_resource_key = !resolved->programs.refreshed_words ? resolved->resource_key : 0;
	m_resolved_reads        = &resolved->programs.reads;
	input_info              = resolved->compute;
	module                  = resolved->compute_module;
	return true;
}

void RenderExecutor::ResolveDrawTargets(CommandBuffer& buffer, uint32_t mrt_mask, bool capture_key) {
	m_draw_targets      = &m_targets;
	auto& targets       = m_targets;
	targets.color_count = 0;
	if (capture_key) {
		CaptureRenderTargetKey(buffer.GetRegisters(), mrt_mask);
	}
	for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
		if ((mrt_mask & (1u << slot)) != 0) {
			ResolveRenderColorTarget(buffer, targets.colors[targets.color_count], slot);
			if (targets.colors[targets.color_count].image_id) {
				targets.color_count++;
			}
		}
	}
	ResolveRenderDepthTarget(buffer, targets.depth);
	const auto colors       = std::span {targets.colors, targets.color_count};
	const auto pass_samples = targets.depth.image_id ? targets.depth.desc.info.samples
	                                                 : targets.colors[0].desc.info.samples;
	if (std::ranges::any_of(colors, [&](const RenderColorInfo& color) {
		    return color.desc.info.samples != pass_samples;
	    })) {
		const auto raster =
		    render_sample_count(buffer.GetRegisters().GetAaConfig().msaa_num_samples);
		const auto dropped = std::ranges::remove_if(colors, [&](const RenderColorInfo& color) {
			return color.desc.info.samples != raster;
		});
		targets.color_count -= static_cast<uint32_t>(dropped.size());
		if (targets.depth.image_id && targets.depth.desc.info.samples != raster) {
			targets.depth = {};
		}
		static std::atomic_bool logged = false;
		if (!logged.exchange(true, std::memory_order_relaxed)) {
			Log::WriteToConsoleAndLog(
			    "Warning: dropping attachments whose sample count differs from the raster.\n");
		}
	}
}

bool RenderExecutor::PrepareDrawRenderState(CommandBuffer& buffer, bool shaders_resolved,
                                            const DrawCallInfo& draw,
                                            DrawRenderState&    state, bool prefer_generic) {
	m_prepared_graphics_pipeline = nullptr;
	m_context.GetImageHeap().BeginDraw();
#if defined(ANYPS5_KYTY)
	if (prefer_generic) PipelineCache::NoteGenericServe(GenericServe::Served);
#endif
	auto* const resolved_programs = std::exchange(m_resolved_programs, nullptr);
	if (shaders_resolved && resolved_programs != nullptr &&
	    !resolved_programs->AcquireDeferredHeap(m_context.GetImageHeap())) {
		const auto topology = state.topology;
		const auto restart  = state.primitive_restart_enable;
		const auto offsets  = state.indirect_offsets;
		const bool indirect = state.indirect_draw;
		ResetDrawRenderState(state, state.VertexStages().size() == 3);
		state.topology                 = topology;
		state.primitive_restart_enable = restart;
		state.indirect_offsets         = offsets;
		state.indirect_draw            = indirect;
		m_draw_resource_key            = 0;
		m_execute_cause                = ExecuteCause::Revalidation;
		shaders_resolved               = false;
	}
	if (!shaders_resolved) {
		const auto begin = Common::SteadyNs();
		Common::SkipLog::Request(0);
		m_context.GetPipelineCache().GetGraphicsPrograms(buffer, state, prefer_generic);
		Bump(g_execute_resolve.here_ns[0], Common::SteadyNs() - begin);
		Bump(g_execute_resolve.here[0][static_cast<size_t>(m_execute_cause)]);
	}
	if (state.vertex_info[0].stage.module == nullptr) {
		Common::SkipLog::Lost(Common::SkipLog::Kind::Draw);
		return false;
	}
	const auto& vp = buffer.GetRegisters().GetScreenViewport();
	if ((vp.screen_scissor_right <= vp.screen_scissor_left ||
	     vp.screen_scissor_bottom <= vp.screen_scissor_top) &&
	    std::ranges::none_of(state.VertexStages(), HasShaderBufferWrites,
	                         &ShaderVertexInputInfo::stage)) {
		return false;
	}
	const auto mrt_mask = state.mrt_mask;
	m_render_targets_reused = TryReuseRenderTargets(buffer.GetRegisters(), mrt_mask);
	if (!m_render_targets_reused) {
		ResolveDrawTargets(buffer, mrt_mask, true);
	}

	if (m_draw_targets->color_count == 0 && !m_draw_targets->depth.image_id && !state.ps_active) {
		LogFramebufferSkip(draw.Name(), m_draw_targets->depth, buffer, draw.index_count, 0);
		Common::SkipLog::Lost(Common::SkipLog::Kind::Draw, Common::SkipLog::Cause::NoFramebuffer,
		                      state.vertex_info[0].stage.module->info.shader_hash);
		return false;
	}

	state.ps_plain = state.ps_active && RecordsNoMipStats(state.ps_input_info.stage);
	const auto generic_stage = [](const ShaderStageRuntime& stage) {
		return stage.module && stage.module->info.bindings.generic_graphics;
	};
	const bool generic = (state.ps_active && generic_stage(state.ps_input_info.stage)) ||
	    std::ranges::any_of(state.VertexStages(), generic_stage, &ShaderVertexInputInfo::stage);
	if (generic) {
		m_prepared_graphics_pipeline =
		    m_context.GetPipelineCache().GetGraphicsPipeline(buffer, state, *m_draw_targets, false, false, true);
		if (m_prepared_graphics_pipeline != nullptr) return true;
		const auto topology = state.topology;
		const auto restart = state.primitive_restart_enable;
		const auto offsets = state.indirect_offsets;
		const bool indirect = state.indirect_draw;
		ResetDrawRenderState(state, state.VertexStages().size() == 3);
		state.topology = topology;
		state.primitive_restart_enable = restart;
		state.indirect_offsets = offsets;
		state.indirect_draw = indirect;
		m_draw_resource_key = 0;
#if defined(ANYPS5_KYTY)
		PipelineCache::NoteGenericServe(GenericServe::PipelineMissing);
#endif
		return PrepareDrawRenderState(buffer, false, draw, state, false);
	}
	return true;
}

static PreparedIndexBuffer PrepareIndexBuffer(CommandBuffer&               buffer,
                                              const DrawIndexBufferSource& source) {
	PreparedIndexBuffer prepared;
	if (source.size == 0) {
		return prepared;
	}
	prepared.type =
	    source.guest_element_size == 4 ? vk::IndexType::eUint32 : vk::IndexType::eUint16;
	if (source.host_data != nullptr) {
		auto& cache     = buffer.GetContext().GetBufferCache();
		const auto [upload_buffer, offset] = cache.StreamUpload(source.host_data, source.size, 16);
		prepared.offset = offset;
		prepared.buffer = upload_buffer->Handle();
	} else {
		auto [buffer_ptr, offset] =
		    buffer.GetContext().GetBufferCache().ObtainRange(source.address, source.size, false);
		prepared.buffer = buffer_ptr->Handle();
		prepared.offset = offset;
	}
	return prepared;
}

static void CommitVertexBuffers(CommandRecorder              vk_buffer,
                                const PreparedVertexBuffers& prepared) {
	if (prepared.count != 0) {
		vk_buffer.bindVertexBuffers2(0, prepared.count, prepared.buffers.data(),
		                             prepared.offsets.data(), prepared.sizes.data(), nullptr);
	}
}

static void CommitIndexBuffer(CommandRecorder vk_buffer, const PreparedIndexBuffer& prepared) {
	if (prepared.buffer == nullptr) {
		return;
	}
	vk_buffer.bindIndexBuffer(prepared.buffer, prepared.offset, prepared.type);
}

static void LogStageTextures(const char* stage_name, const ShaderStageRuntime& stage) {
	if (!stage) {
		return;
	}
	const auto& program  = stage.module->info;
	const auto& snapshot = *stage.resources;
	for (uint32_t i = 0; i < program.info.images.size(); i++) {
		const auto& image    = program.info.images[i];
		const char* indirect = image.heap ? "heap"
		                       : image.table != ShaderRecompiler::IR::ImageResource::NoImageTable
		                           ? "table"
		                           : nullptr;
		if (indirect != nullptr || i >= snapshot.images.size() ||
		    snapshot.images[i].dword_count < 8u) {
			LOGF("  %s texture[%u]: hash=0x%016" PRIx64 " source=%u %s\n", stage_name, i,
			     program.shader_hash, image.source, indirect != nullptr ? indirect : "unresolved");
			continue;
		}
		const auto r     = DecodeNativeDescriptor<ShaderTextureResource>(snapshot.images[i]);
		const auto width = static_cast<uint32_t>(r.Width5()) + 1u;
		LOGF("  %s texture[%u]: hash=0x%016" PRIx64 " source=%u usage=%s addr=0x%010" PRIx64
		     " type=%u fmt=%u extent=%ux%u pitch=%u depth=%u tile=%u\n",
		     stage_name, i, program.shader_hash, image.source,
		     image.written ? "read-write" : "read-only", r.Base40(),
		     static_cast<uint32_t>(r.Type()), static_cast<uint32_t>(r.Format()), width,
		     static_cast<uint32_t>(r.Height5()) + 1u,
		     TileGetTexturePitch(r.Format(), width, r.TileMode()),
		     static_cast<uint32_t>(r.Depth()) + 1u, static_cast<uint32_t>(r.TileMode()));
	}
}

// Raw, pre-prepare diagnostic.  It runs at the entry of DrawIndex/DrawAuto,
// before any thin/table path, render-target resolution, or
// PrepareDrawRenderState can refuse the draw.  It only needs the register
// snapshot and user config, so it cannot be lost to a missing color target or
// a failed pipeline prepare.
static void LogLoadingDiagRawIfNeeded(const CommandBuffer& buffer, const DrawCallInfo& draw) {
	if (!Libs::Graphics::LoadingDiag::Enabled()) {
		return;
	}
	const auto& ctx   = buffer.GetRegisters();
	const auto& ucfg  = buffer.GetUserConfig();
	const auto& vp    = ctx.GetScreenViewport();
	const auto& vp0   = vp.viewports[0];
	const auto& rt    = ctx.GetRenderTarget(0);
	const auto  target = Libs::Graphics::LoadingDiag::Extent {rt.attrib2.width + 1u,
	                                                          rt.attrib2.height + 1u};

	Libs::Graphics::LoadingDiag::Sample sample;
	sample.draw_name      = draw.Name();
	sample.frame          = buffer.GetContext().GetGpu().GetFrameNum();
	sample.target         = target;
	sample.target_attrib2 = target;
	sample.target_address = rt.base.addr;
	sample.window  = {Config::GetScreenWidth(), Config::GetScreenHeight()};
	sample.display = Libs::Graphics::LoadingDiag::OutputExtent(
	    std::getenv("APS5_OUTPUT_RESOLUTION"), sample.window);
	sample.viewport = Libs::Graphics::LoadingDiag::ViewportRect(
	    vp0.xscale, vp0.xoffset, vp0.yscale, vp0.yoffset);
	const auto sc = calc_final_scissor(vp, ctx.GetScanModeControl(),
	                                   vk::Extent2D {target.width, target.height}, 0);
	sample.scissor = {sc.left, sc.top, sc.right, sc.bottom};
	sample.viewport_scissor = {vp0.viewport_scissor_left, vp0.viewport_scissor_top,
	                           vp0.viewport_scissor_right, vp0.viewport_scissor_bottom};
	sample.index_count    = draw.index_count;
	sample.instance_count = draw.instance_count;
	sample.indexed        = draw.indexed;
	sample.prim_type      = static_cast<uint32_t>(ucfg.GetPrimType());
	sample.rect_list      = Prospero::IsRectList(ucfg.GetPrimType());

	// Raw root/vertex constants, available before shader translation.  They
	// are useful when a rect-list draw covers only part of a full viewport.
	const auto& shaders = buffer.GetShaders();
	const uint32_t* user_values = shaders.GetPs().ps_user_sgpr.value;
	bool            any_user    = false;
	for (uint32_t i = 0; i < sample.user_data.size(); ++i) any_user |= user_values[i] != 0;
	if (!any_user) {
		user_values = shaders.GetVs().gs_user_sgpr.value;
		for (uint32_t i = 0; i < sample.user_data.size(); ++i) any_user |= user_values[i] != 0;
	}
	if (!any_user) {
		user_values = shaders.GetVs().hs_user_sgpr.value;
		for (uint32_t i = 0; i < sample.user_data.size(); ++i) any_user |= user_values[i] != 0;
	}
	if (any_user) {
		sample.user_data_count = static_cast<uint32_t>(sample.user_data.size());
		std::copy_n(user_values, sample.user_data.size(), sample.user_data.begin());
	}

	const auto& fsr = ctx.GetFsr();
	sample.fsr.enabled      = fsr.Enabled();
	sample.fsr.revision     = fsr.WindowRevision();
	sample.fsr.recursion[0] = fsr.recursions[0];
	sample.fsr.recursion[1] = fsr.recursions[1];
	sample.fsr.window_left  = fsr.window_left;
	sample.fsr.window_right = fsr.window_right;
	sample.fsr.control_points_x = fsr.control_points_x;
	sample.fsr.control_points_y = fsr.control_points_y;
	sample.fsr.alpha_x          = fsr.alpha_x;
	sample.fsr.alpha_y          = fsr.alpha_y;
	const auto window = fsr.Window(sample.target.width, sample.target.height);
	sample.fsr.window = {static_cast<int32_t>(window.left), static_cast<int32_t>(window.top),
	                     static_cast<int32_t>(window.right), static_cast<int32_t>(window.bottom)};
	sample.fsr.window_valid = window.Valid();

	// The rect-list loading draw's first two user-data words look like a
	// 64-bit guest pointer (e.g. 0x10_4ae3ecb8).  Try the backing-safe read
	// first; if the range is GPU-local this fails and the CaptureReadback
	// probe (when enabled) is the correct path.
	if (sample.rect_list && sample.user_data_count >= 2) {
		static std::atomic<uint32_t> probe_count {0};
		const bool log_words = probe_count.fetch_add(1) < 128;
		const auto low       = static_cast<uint64_t>(sample.user_data[0]);
		const auto high      = static_cast<uint64_t>(sample.user_data[1]);
		const char* dump_dir = std::getenv("KYTY_DIAG_LOADING_DUMP_DIR");
		static std::atomic<uint32_t> dump_count {0};
		for (const auto address: {low, (high << 32u) | low, ((high & 0xffffu) << 32u) | low}) {
			if (address < 0x1000000000ull || address >= 0x100000000000ull) continue;
			uint32_t words[16] {};
			if (!Libs::LibKernel::Memory::TryReadBacking(address, words, sizeof(words))) {
				if (log_words) {
					std::fprintf(stderr, "[loading-diag] rawmem addr=0x%llx ok=no\n",
					             static_cast<unsigned long long>(address));
				}
				continue;
			}
			if (log_words) {
				std::fprintf(stderr, "[loading-diag] rawmem addr=0x%llx ok=yes words=",
				             static_cast<unsigned long long>(address));
				for (uint32_t i = 0; i < 16; i++) {
					std::fprintf(stderr, "%s0x%08x", i == 0 ? "" : ",", words[i]);
				}
				std::fprintf(stderr, "\n");
			}
			if (dump_dir != nullptr && *dump_dir != '\0' && dump_count.fetch_add(1) < 2048) {
				std::vector<uint8_t> bytes(0x2000);
				if (Libs::LibKernel::Memory::TryReadBacking(address, bytes.data(), bytes.size())) {
					char path[1024] {};
					std::snprintf(path, sizeof(path), "%s/loading-%012llx-frame%u.bin", dump_dir,
					              static_cast<unsigned long long>(address), sample.frame);
					std::ofstream out(path, std::ios::binary | std::ios::trunc);
					out.write(reinterpret_cast<const char*>(bytes.data()),
					          static_cast<std::streamsize>(bytes.size()));
					// Follow the 64-bit pointer/size pairs in the first few
					// loading records so the nested descriptor blocks and rect
					// constants are captured too.
					if (sample.frame <= 8) {
						static std::atomic<uint32_t> nested_dump_count {0};
						for (size_t off = 0; off + 8 <= bytes.size() &&
						                     nested_dump_count.load() < 64;
						     off += 8) {
							uint64_t low = 0;
							uint64_t high = 0;
							std::memcpy(&low, bytes.data() + off, 4);
							std::memcpy(&high, bytes.data() + off + 4, 4);
							if (high > 0xffff || low < 0x10000000ull) continue;
							const auto nested_address = (high << 32u) | low;
							if (nested_address < 0x1000000000ull ||
							    nested_address >= 0x100000000000ull) {
								continue;
							}
							std::vector<uint8_t> nested(0x2000);
							if (!Libs::LibKernel::Memory::TryReadBacking(
							        nested_address, nested.data(), nested.size())) {
								continue;
							}
							if (nested_dump_count.fetch_add(1) >= 64) break;
							char nested_path[1024] {};
							std::snprintf(nested_path, sizeof(nested_path),
							              "%s/nested-%012llx-frame%u.bin", dump_dir,
							              static_cast<unsigned long long>(nested_address),
							              sample.frame);
							std::ofstream nested_out(nested_path,
							                         std::ios::binary | std::ios::trunc);
							nested_out.write(reinterpret_cast<const char*>(nested.data()),
							                 static_cast<std::streamsize>(nested.size()));
						}
					}
				}
			}
		}
		if (log_words) std::fflush(stderr);
	}

	const auto analysis = Libs::Graphics::LoadingDiag::Analyze(sample);
	// Log every distinct raw draw state.  The loading draw can be refused
	// before the post-prepare hook and can have a full target/viewport/scissor
	// with the quarter-screen encoded only in its vertex/rect constants, so a
	// candidate filter here would lose the one line we need.
	static thread_local std::array<uint64_t, 256> recent_hashes {};
	static thread_local uint32_t                  next_hash = 0;
	// Re-log a state once per ~10 s (300 frames at 30 fps) so a later loading
	// frame is not hidden by an identical state logged during startup.
	const auto hash = Libs::Graphics::LoadingDiag::StateHash(sample) ^
	                  (static_cast<uint64_t>(sample.frame / 300u) * 0x9e3779b97f4a7c15ull);
	for (const auto value: recent_hashes) {
		if (value == hash) {
			return;
		}
	}
	recent_hashes[next_hash++ % recent_hashes.size()] = hash;
	if (g_loading_diag_raw_log_count.fetch_add(1) >= 4096) {
		return;
	}
	const auto line = Libs::Graphics::LoadingDiag::Format(sample, analysis, true);
	std::fprintf(stderr, "%s\n", line.c_str());
	std::fflush(stderr);
}

// Enriched, post-prepare diagnostic.  It is off unless KYTY_DIAG_LOADING is
// set and never changes the draw state.  It adds the resolved texture extents
// and user-data words that are only available after PrepareDrawRenderState.
static void LogLoadingDiagIfNeeded(const CommandBuffer& buffer, const DrawCallInfo& draw,
                                   const DrawRenderState& state, const DrawTargets& targets) {
	if (!Libs::Graphics::LoadingDiag::Enabled()) {
		return;
	}
	if (targets.color_count == 0) {
		return;
	}
	const auto& color = targets.colors[0];
	if (!color.image_id) {
		return;
	}

	const auto& ctx   = buffer.GetRegisters();
	const auto& ucfg  = buffer.GetUserConfig();
	const auto& vp    = ctx.GetScreenViewport();
	const auto& vp0   = vp.viewports[0];
	const auto  extent = color.Extent();
	const auto  sc    = calc_final_scissor(
	    vp, ctx.GetScanModeControl(), vk::Extent2D {extent.width, extent.height}, 0);

	Libs::Graphics::LoadingDiag::Sample sample;
	sample.draw_name = draw.Name();
	sample.frame     = buffer.GetContext().GetGpu().GetFrameNum();
	sample.target    = {extent.width, extent.height};
	const auto& attrib2 = ctx.GetRenderTarget(0).attrib2;
	sample.target_attrib2 = {attrib2.width + 1u, attrib2.height + 1u};
	sample.target_address = color.desc.info.data.address;
	sample.target_size    = color.desc.info.data.size;
	sample.window  = {Config::GetScreenWidth(), Config::GetScreenHeight()};
	sample.display = Libs::Graphics::LoadingDiag::OutputExtent(
	    std::getenv("APS5_OUTPUT_RESOLUTION"), sample.window);

	sample.viewport = Libs::Graphics::LoadingDiag::ViewportRect(
	    vp0.xscale, vp0.xoffset, vp0.yscale, vp0.yoffset);
	sample.scissor = {sc.left, sc.top, sc.right, sc.bottom};
	sample.viewport_scissor = {vp0.viewport_scissor_left, vp0.viewport_scissor_top,
	                           vp0.viewport_scissor_right, vp0.viewport_scissor_bottom};

	sample.index_count    = draw.index_count;
	sample.instance_count = draw.instance_count;
	sample.indexed        = draw.indexed;
	sample.prim_type      = static_cast<uint32_t>(ucfg.GetPrimType());
	sample.rect_list      = Prospero::IsRectList(ucfg.GetPrimType());
	sample.ps_inputs      = state.ps_input_info.input_num;
	sample.param_export_mask =
	    state.vertex_info[0].stage ? state.vertex_info[0].stage.module->info.param_export_mask : 0;
	sample.rect_skip = sample.rect_list && state.vertex_info[0].buffers_num == 0 &&
	                   sample.param_export_mask == 0 && sample.ps_inputs != 0;

	if (state.ps_active && state.ps_input_info.stage) {
		const auto& program  = state.ps_input_info.stage.module->info;
		const auto& snapshot = *state.ps_input_info.stage.resources;
		sample.image_total  = static_cast<uint32_t>(program.info.images.size());
		sample.user_data_count =
		    static_cast<uint32_t>(std::min(snapshot.user_data.size(), sample.user_data.size()));
		std::copy_n(snapshot.user_data.begin(), sample.user_data_count, sample.user_data.begin());
		for (uint32_t i = 0; i < program.info.images.size(); ++i) {
			const auto& image = program.info.images[i];
			if (image.table != ShaderRecompiler::IR::ImageResource::NoImageTable) {
				sample.table_images++;
			}
			if (image.heap) {
				sample.heap_images++;
			}
		}
		static std::atomic<uint32_t> image_desc_log_count {0};
		for (uint32_t i = 0; i < program.info.images.size() && i < snapshot.images.size() &&
		                 image_desc_log_count.load() < 64;
		     ++i) {
			const auto& image = program.info.images[i];
			const auto& value = snapshot.images[i];
			if (value.dword_count < 8u ||
			    (!image.heap && image.table == ShaderRecompiler::IR::ImageResource::NoImageTable)) {
				continue;
			}
			if (image_desc_log_count.fetch_add(1) >= 64) break;
			std::fprintf(stderr,
			             "[loading-diag] imagedesc frame=%u slot=%u table=%u heap=%d table_cap=%u "
			             "root=%u words=",
			             sample.frame, i, image.table, image.heap ? 1 : 0, image.table_capacity,
			             image.indirect_root);
			for (uint32_t d = 0; d < 8; d++) {
				std::fprintf(stderr, "%s%08x", d == 0 ? "" : ",", value.dwords[d]);
			}
			std::fprintf(stderr, "\n");
		}
		for (uint32_t i = 0; i < program.info.images.size() && i < sample.textures.size(); ++i) {
			const auto& image = program.info.images[i];
			if (image.heap || image.table != ShaderRecompiler::IR::ImageResource::NoImageTable ||
			    i >= snapshot.images.size() || snapshot.images[i].dword_count < 8u) {
				continue;
			}
			const auto descriptor =
			    DecodeNativeDescriptor<ShaderTextureResource>(snapshot.images[i]);
			auto& texture      = sample.textures[sample.texture_count++];
			texture.address    = descriptor.Base40();
			texture.extent     = {static_cast<uint32_t>(descriptor.Width5()) + 1u,
			                      static_cast<uint32_t>(descriptor.Height5()) + 1u};
			texture.format     = static_cast<uint32_t>(descriptor.Format());
			texture.tile_mode  = static_cast<uint32_t>(descriptor.TileMode());
			texture.valid      = true;
		}
	}

	const auto& vertex_info = state.vertex_info[0];
	sample.vertex_buffer_count = static_cast<uint32_t>(vertex_info.buffers_num);
	if (vertex_info.buffers_num > 0) {
		const auto& vb          = vertex_info.buffers[0];
		sample.vertex0_address  = vb.addr;
		sample.vertex0_stride   = vb.stride;
		sample.vertex0_records  = vb.num_records;
	}

	const auto& fsr = ctx.GetFsr();
	sample.fsr.enabled      = fsr.Enabled();
	sample.fsr.revision     = fsr.WindowRevision();
	sample.fsr.recursion[0] = fsr.recursions[0];
	sample.fsr.recursion[1] = fsr.recursions[1];
	sample.fsr.window_left  = fsr.window_left;
	sample.fsr.window_right = fsr.window_right;
	sample.fsr.control_points_x = fsr.control_points_x;
	sample.fsr.control_points_y = fsr.control_points_y;
	sample.fsr.alpha_x          = fsr.alpha_x;
	sample.fsr.alpha_y          = fsr.alpha_y;
	const auto window = fsr.Window(sample.target.width, sample.target.height);
	sample.fsr.window = {static_cast<int32_t>(window.left), static_cast<int32_t>(window.top),
	                     static_cast<int32_t>(window.right), static_cast<int32_t>(window.bottom)};
	sample.fsr.window_valid = window.Valid();

	// Asynchronous, renderer-owned readback of the loading target image.  The
	// request and the poll both happen on the render thread; CaptureReadback
	// records the transfer at the next safe frame point and never blocks the
	// GPU thread.  The bytes are the guest tiled image layout.
	if (const char* readback_dir = std::getenv("KYTY_DIAG_LOADING_READBACK_DIR");
	    readback_dir != nullptr && *readback_dir != '\0') {
		struct PendingReadback {
			Libs::Graphics::CaptureReadback::Ticket ticket;
			std::string                             path;
			uint64_t                                address = 0;
			uint64_t                                size    = 0;
		};
		static std::vector<PendingReadback> pending;
		auto& capture = buffer.GetContext().GetCaptureReadback();
		for (auto at = pending.begin(); at != pending.end();) {
			if (!capture.Poll(at->ticket)) {
				++at;
				continue;
			}
			const auto& result = *at->ticket;
			if (result.Succeeded()) {
				std::ofstream out(at->path, std::ios::binary | std::ios::trunc);
				out.write(reinterpret_cast<const char*>(result.bytes.data()),
				          static_cast<std::streamsize>(result.bytes.size()));
			}
			std::fprintf(stderr,
			             "[loading-diag] readback addr=0x%llx size=%llu status=%s bytes=%zu "
			             "detail=%s path=%s\n",
			             static_cast<unsigned long long>(at->address),
			             static_cast<unsigned long long>(at->size),
			             Libs::Graphics::CaptureReadback::StatusName(result.status),
			             result.bytes.size(), result.detail.c_str(), at->path.c_str());
			std::fflush(stderr);
			at = pending.erase(at);
		}
		const bool capture_target =
		    sample.target_address == 0x1058ac0000ull ||
		    sample.target_address == 0x10564a0000ull ||
		    sample.target_address == 0x1055c20000ull;
		static std::atomic<uint32_t> requested_count {0};
		static std::array<uint64_t, 8> requested_targets {};
		bool already_requested = false;
		for (uint32_t i = 0; i < requested_count.load(); ++i) {
			already_requested |= requested_targets[i] == sample.target_address;
		}
		if (sample.rect_list && capture_target && sample.target_size != 0 &&
		    sample.frame >= 300 && sample.frame < 420 && !already_requested &&
		    requested_count.fetch_add(1) < requested_targets.size()) {
			requested_targets[requested_count.load() - 1] = sample.target_address;
			auto ticket = capture.Request(sample.target_address, sample.target_size);
			if (ticket) {
				char path[1024] {};
				std::snprintf(path, sizeof(path), "%s/target-%012llx-frame%u-full.bin",
				              readback_dir,
				              static_cast<unsigned long long>(sample.target_address), sample.frame);
				pending.push_back(PendingReadback {
				    ticket, path, sample.target_address, sample.target_size});
				std::fprintf(stderr,
				             "[loading-diag] readback request addr=0x%llx size=%llu path=%s\n",
				             static_cast<unsigned long long>(sample.target_address),
				             static_cast<unsigned long long>(sample.target_size), path);
			}
			std::fflush(stderr);
		}
	}

	const auto analysis = Libs::Graphics::LoadingDiag::Analyze(sample);
	static std::atomic<bool> post_probe_logged {false};
	if (!post_probe_logged.exchange(true, std::memory_order_relaxed)) {
		std::fprintf(stderr,
		             "[loading-diag] post entered frame=%u rect=%d textures=%u target=%ux%u "
		             "candidate=%d\n",
		             sample.frame, sample.rect_list ? 1 : 0, sample.texture_count,
		             sample.target.width, sample.target.height, analysis.candidate ? 1 : 0);
		std::fflush(stderr);
	}
	if (!analysis.candidate && !(sample.rect_list && analysis.fullscreen_like) &&
	    sample.image_total == 0) {
		return;
	}
	static thread_local std::array<uint64_t, 64> recent_hashes {};
	static thread_local uint32_t                 next_hash = 0;
	const auto                                  hash      = Libs::Graphics::LoadingDiag::StateHash(sample);
	for (const auto value: recent_hashes) {
		if (value == hash) {
			return;
		}
	}
	recent_hashes[next_hash++ % recent_hashes.size()] = hash;
	if (g_loading_diag_log_count.fetch_add(1) >= 512) {
		return;
	}
	const auto line = Libs::Graphics::LoadingDiag::Format(sample, analysis);
	std::fprintf(stderr, "%s\n", line.c_str());
	std::fflush(stderr);
}

static void LogDrawStateIfNeeded(const CommandBuffer& buffer, const DrawCallInfo& draw,
                                 const DrawRenderState& state, const DrawTargets& targets,
                                 uint32_t index_type_and_size, const void* index_addr) {
	LogLoadingDiagIfNeeded(buffer, draw, state, targets);
	if (!graphics_debug_dump_enabled()) {
		return;
	}

	static constexpr const char* stage_names[] = {"??", "VS", "PS", "CS", "MS", "LS", "HS", "DS"};
	for (const auto& vertex: state.VertexStages()) {
		LogStageTextures(stage_names[static_cast<uint32_t>(vertex.logical_stage)], vertex.stage);
	}
	if (state.ps_active) {
		LogStageTextures("PS", state.ps_input_info.stage);
	}

	if (!draw.indexed && !Prospero::IsRectList(buffer.GetUserConfig().GetPrimType())) {
		return;
	}

	static const RenderColorInfo none {};

	const auto& color = targets.color_count != 0 ? targets.colors[0] : none;
	if (state.ps_active) {
		LogDrawTargetState(draw.Name(), color, targets.depth, buffer, state.ps_input_info,
		                   draw.index_count, 0);
	}
	LogDrawInputState(buffer, color, state.vertex_info[0], index_type_and_size, draw.index_count,
	                  index_addr);
}

// Optional diagnostic limit on patches per draw. Off by default: valid guests
// may issue more than a few thousand patches in one draw, so the only automatic
// bound is the real index-buffer capacity (and the host indirect-command limit
// on the indirect path). Set KYTY_TESS_MAX_PATCHES=N to opt in to a hard cap.
static uint64_t TessellationPatchDiagnosticCap() {
	static const uint64_t cap = [] -> uint64_t {
		const char* value = std::getenv("KYTY_TESS_MAX_PATCHES");
		if (value == nullptr || *value == '\0') return std::numeric_limits<uint64_t>::max();
		char*      end     = nullptr;
		const auto parsed  = std::strtoull(value, &end, 0);
		if (end == value || *end != '\0' || parsed == 0) {
			return std::numeric_limits<uint64_t>::max();
		}
		return parsed;
	}();
	return cap;
}

static bool TessellationPatchDraw(const HW::UserConfig& ucfg, const DrawRenderState& state) {
	return state.vertex_info[1].stage.module != nullptr ||
	       ucfg.GetPrimType() == Prospero::PrimitiveType::kPatch;
}

static bool TessellationIndirectValidation() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_TESS_INDIRECT_VALIDATION");
		return value == nullptr || value[0] != '0';
	}();
	return enabled;
}

static uint32_t TessellationMaxIndices(const DrawCallInfo& draw, const DrawRenderState& state,
                                       const DrawIndexBufferSource& index_source) {
	const auto& tess = state.vertex_info[0].tess;
	// The index buffer supplies input control points; the TCS output size changes
	// patch output but not how many vertices a patch consumes from the index buffer.
	const auto cp = std::max<uint32_t>(
	    1u, tess.input_control_points != 0 ? tess.input_control_points : tess.output_control_points);
	uint64_t available = std::numeric_limits<uint64_t>::max();
	if (draw.indexed && index_source.size != 0 && index_source.guest_element_size != 0) {
		available = std::min<uint64_t>(available, index_source.size / index_source.guest_element_size);
	}
	// Keep whole patches, but never truncate to an arbitrary default.
	const auto patches = std::min(available / uint64_t {cp}, TessellationPatchDiagnosticCap());
	const auto indices = patches >= std::numeric_limits<uint64_t>::max() / uint64_t {cp}
	                        ? std::numeric_limits<uint64_t>::max()
	                        : patches * uint64_t {cp};
	return static_cast<uint32_t>(std::min<uint64_t>(indices, std::numeric_limits<uint32_t>::max()));
}

void RenderExecutor::EmitDrawPrimitives(const HW::UserConfig& ucfg, CommandRecorder vk_buffer,
                                        const DrawCallInfo& draw, int32_t vertex_offset,
                                        uint32_t first_instance, uint32_t max_indices) {
	auto count = draw.index_count;
	if (count > max_indices) {
		LOGF("GPU: clamped tessellation draw indices %u -> %u (bound %u, patch limit %llu)\n",
		     count, max_indices, max_indices,
		     static_cast<unsigned long long>(TessellationPatchDiagnosticCap()));
		count = max_indices;
	}
	if (count == 0 || draw.instance_count == 0) {
		return;
	}
	switch (ucfg.GetPrimType()) {
		case Prospero::PrimitiveType::kPointList:
		case Prospero::PrimitiveType::kLineList:
		case Prospero::PrimitiveType::kLineStrip:
		case Prospero::PrimitiveType::kTriList:
		case Prospero::PrimitiveType::kTriFan:
		case Prospero::PrimitiveType::kTriStrip:
		case Prospero::PrimitiveType::kRectList:
		case Prospero::PrimitiveType::kPolygon:
		case Prospero::PrimitiveType::kRectListLegacy:
		case Prospero::PrimitiveType::kPatch:
			if (draw.indexed) {
				vk_buffer.drawIndexed(count, draw.instance_count, 0, vertex_offset, first_instance);
			} else {
				vk_buffer.draw(count, draw.instance_count, static_cast<uint32_t>(vertex_offset),
				               first_instance);
			}
			break;
		case Prospero::PrimitiveType::kQuadListLegacy:
			EXIT_NOT_IMPLEMENTED((draw.index_count & 0x3u) != 0);
			for (uint32_t i = 0; i < draw.index_count; i += 4) {
				if (draw.indexed) {
					vk_buffer.drawIndexed(4, draw.instance_count, i, vertex_offset, first_instance);
				} else {
					vk_buffer.draw(4, draw.instance_count, i + static_cast<uint32_t>(vertex_offset),
					               first_instance);
				}
			}
			break;
		default: EXIT("unknown primitive type: %u\n", static_cast<uint32_t>(ucfg.GetPrimType()));
	}
}

void RenderExecutor::EmitIndirectDrawPrimitives(CommandRecorder vk_buffer, bool indexed,
                                                std::pair<Buffer*, uint64_t> args_buffer,
                                                std::pair<Buffer*, uint64_t> count_buffer, uint32_t count,
                                                uint32_t stride) {
	if (count_buffer.first != nullptr) {
		if (indexed) {
			vk_buffer.drawIndexedIndirectCount(args_buffer.first->Handle(), args_buffer.second,
			                                   count_buffer.first->Handle(), count_buffer.second, count, stride);
		} else {
			vk_buffer.drawIndirectCount(args_buffer.first->Handle(), args_buffer.second,
			                            count_buffer.first->Handle(), count_buffer.second, count, stride);
		}
	} else if (indexed) {
		vk_buffer.drawIndexedIndirect(args_buffer.first->Handle(), args_buffer.second, count, stride);
	} else {
		vk_buffer.drawIndirect(args_buffer.first->Handle(), args_buffer.second, count, stride);
	}
}

void RenderExecutor::EmitValidatedIndirectDraws(CommandRecorder vk_buffer, bool indexed,
                                                  std::pair<Buffer*, uint64_t> args_buffer,
                                                  std::pair<Buffer*, uint64_t> count_buffer,
                                                  uint64_t args_address, uint64_t count_address,
                                                  uint32_t command_count,
                                                  uint32_t stride, uint32_t geometry_vertex_bound,
                                                  uint32_t index_capacity, uint64_t vs_hash_for_diag,
                                                  uint64_t ps_hash_for_diag) {
	const auto command_size = indexed ? sizeof(vk::DrawIndexedIndirectCommand)
	                                  : sizeof(vk::DrawIndirectCommand);
	uint32_t commands = command_count;
	if (count_buffer.first != nullptr) {
		m_context.GetBufferCache().ReadMemory(count_address, sizeof(uint32_t));
		uint32_t gpu_commands = 0;
		std::memcpy(&gpu_commands, reinterpret_cast<const uint8_t*>(count_address),
		            sizeof(gpu_commands));
		if (gpu_commands < commands) {
			LOGF("GPU: clamped indirect commands %u -> %u (guest count buffer)\n", commands, gpu_commands);
			commands = gpu_commands;
		}
	}
	const auto host_limit = std::max<uint32_t>(
	    1u, m_context.GetGraphics().physical_device_properties.limits.maxDrawIndirectCount);
	if (commands > host_limit) {
		LOGF("GPU: clamped indirect commands %u -> %u (host limit)\n", commands, host_limit);
		commands = host_limit;
	}
	if (stride == 0u || stride < command_size) {
		LOGF("GPU: clamped indirect commands %u -> 1 (bad stride %u)\n", commands, stride);
		commands = std::min<uint32_t>(commands, 1u);
	}
	constexpr uint32_t kMaxIndirectVertexCount = 1u << 24;
	constexpr uint32_t kMaxIndirectInstanceCount = 1u << 16;
	for (uint32_t i = 0; i < commands; ++i) {
		const auto address = args_address + uint64_t {i} * stride;
		if (!args_buffer.first->IsInBounds(address, command_size)) {
			LOGF("GPU: skipped indirect command %u outside args buffer\n", i);
			break;
		}
		m_context.GetBufferCache().ReadMemory(address, command_size);
		const auto* bytes = reinterpret_cast<const uint8_t*>(address);
		uint32_t count = 0, instances = 0, first = 0, first_instance = 0;
		int32_t vertex_offset = 0;
		if (indexed) {
			vk::DrawIndexedIndirectCommand cmd {};
			std::memcpy(&cmd, bytes, sizeof(cmd));
			count = cmd.indexCount; instances = cmd.instanceCount; first = cmd.firstIndex;
			first_instance = cmd.firstInstance; vertex_offset = cmd.vertexOffset;
			if (index_capacity != 0) {
				if (first >= index_capacity) {
					LOGF("GPU: skipped indexed indirect command %u at/after index capacity %u\n", i, index_capacity);
					continue;
				}
				if (count > index_capacity - first) {
					LOGF("GPU: clamped indexed indirect command %u indices %u -> %u (index capacity)\n",
					     i, count, index_capacity - first);
					count = index_capacity - first;
				}
			}
		} else {
			vk::DrawIndirectCommand cmd {};
			std::memcpy(&cmd, bytes, sizeof(cmd));
			count = cmd.vertexCount; instances = cmd.instanceCount; first = cmd.firstVertex;
			first_instance = cmd.firstInstance;
			if (geometry_vertex_bound != 0) {
				if (first >= geometry_vertex_bound) {
					LOGF("GPU: skipped indirect command %u at/after vertex capacity %u\n", i, geometry_vertex_bound);
					continue;
				}
				if (count > geometry_vertex_bound - first) {
					LOGF("GPU: clamped indirect command %u vertices %u -> %u (vertex capacity)\n",
					     i, count, geometry_vertex_bound - first);
					count = geometry_vertex_bound - first;
				}
			}
		}
		static const bool diag_enabled = std::getenv("KYTY_DIAG_COUNT_WORD") != nullptr;
		if (diag_enabled && vs_hash_for_diag == 0x6f9e978243267b71ull) {
			LOGF("E2DIAG indirect-family vs=0x%016" PRIx64 " ps=0x%016" PRIx64 " cmd=%u addr=0x%016" PRIx64
			     " stride=%u count=%u instances=%u first=%u first_instance=%u vertex_offset=%d "
			     "geometry_bound=%u index_capacity=%u\n",
			     vs_hash_for_diag, ps_hash_for_diag, i,
			     static_cast<unsigned long long>(address), stride, count, instances, first,
			     first_instance, vertex_offset, geometry_vertex_bound, index_capacity);
		}
		if (count == 0 || instances == 0) {
			LOGF("GPU: skipped zero-count indirect command %u\n", i);
			continue;
		}
		// Class R (E3): when no real geometry/index bound applies, the sanity
		// caps are the only bound left. Clamping a garbage command to them
		// still emits up to 2^24 vertices x 2^16 instances, which wedges the
		// GPU (ring timeout) when the args buffer was never written by its
		// producer (e.g. producer dispatch skipped under the frame budget) and
		// holds stale data. Such args are not credible: skip the command
		// (logged) instead of clamping it into a wedging draw. Commands that
		// were clamped to a real buffer bound above are not affected.
		const bool geometry_bounded = indexed ? index_capacity != 0 : geometry_vertex_bound != 0;
		// Class R (E3 follow-up): garbage args can also land WITHIN the sanity
		// caps (validation run input-0x70726f6738 wedged with no sanity skip
		// firing). When any sync compile was budget-skipped this frame, the
		// compute producer of unbounded indirect args may not have run, so
		// the buffer contents are stale garbage of arbitrary magnitude within
		// caps. Distrust unbounded commands for the rest of the frame (they
		// re-validate next frame once the producer has run); geometry-bounded
		// commands keep the path above. Logged per command.
		if (!geometry_bounded && m_context.GetPipelineCache().AnySyncBudgetSkipWithinFlips(8)) {
			LOGF("GPU: skipped indirect command %u count %u instances %u (unbounded args in a "
			     "frame with budget-skipped producer compiles; stale/unwritten args?)\n",
			     i, count, instances);
			continue;
		}
		if (!geometry_bounded && count > kMaxIndirectVertexCount) {
			LOGF("GPU: skipped indirect command %u count %u (exceeds sanity bound %u, no "
			     "geometry bound; stale/unwritten args?)\n",
			     i, count, kMaxIndirectVertexCount);
			continue;
		}
		if (instances > kMaxIndirectInstanceCount) {
			LOGF("GPU: skipped indirect command %u instances %u (exceeds sanity bound %u; "
			     "stale/unwritten args?)\n",
			     i, instances, kMaxIndirectInstanceCount);
			continue;
		}
		if (indexed) {
			vk_buffer.drawIndexed(count, instances, first, vertex_offset, first_instance);
		} else {
			vk_buffer.draw(count, instances, first, first_instance);
		}
	}
}

bool RenderExecutor::CopyDepthToColor(CommandBuffer& buffer, const DrawCallInfo& draw,
                                      const DrawEmitInfo& emit, const DrawRenderState& state) {
	if (!buffer.GetRegisters().GetRenderControl().copy_depth_to_color) {
		return false;
	}
	auto& ucfg = buffer.GetUserConfig();
	const auto& hw = buffer.GetRegisters();
	auto&       depth = m_draw_targets->depth;
	auto&       color = m_draw_targets->colors[0];
	EXIT_NOT_IMPLEMENTED(
	    !m_context.GetGraphics().maintenance8_enabled ||
	    !Prospero::IsRectList(ucfg.GetPrimType()) || draw.indexed || draw.index_count != 3 ||
	    draw.instance_count != 1 || emit.vertex_offset != 0 || emit.first_instance != 0 ||
	    m_draw_targets->color_count != 1 || color.target_slot != 0 || !depth.image_id ||
	    color.desc.info.samples != 1 || depth.desc.info.extent.width != color.Extent().width ||
	    depth.desc.info.extent.height != color.Extent().height ||
	    depth.desc.view_info.layer_count != 1 || color.desc.view_info.layer_count != 1 ||
	    hw.GetBlendControl(0).enable || state.ps_input_info.ps_pixel_kill_enable ||
	    state.ps_input_info.ps_depth_export_enable ||
	    state.ps_input_info.ps_sample_mask_export_enable);
	vk::ImageAspectFlags feedback;
	const auto rendering = AcquireRenderTargets(buffer, &color, 1, depth, feedback);
	if (depth.load_clear_aspects) {
		buffer.BeginRendering(rendering);
	}
	auto& cache = m_context.GetTextureCache();
	auto& source = cache.GetImage(depth.image_id);
	auto& destination = cache.GetImage(color.image_id);
	EXIT_NOT_IMPLEMENTED((source.backing.format != vk::Format::eD32Sfloat &&
	                      source.backing.format != vk::Format::eD32SfloatS8Uint) ||
	                     destination.backing.format != vk::Format::eR32Sfloat);
	const auto rect = calc_final_scissor(hw.GetScreenViewport(), hw.GetScanModeControl(),
	                                    {rendering.width, rendering.height}, 0);
	if (rect.right > rect.left && rect.bottom > rect.top) {
		const vk::ImageCopy region {
		    {vk::ImageAspectFlagBits::eDepth, depth.desc.view_info.base_level,
		     depth.desc.view_info.base_layer, 1}, {rect.left, rect.top, 0},
		    {vk::ImageAspectFlagBits::eColor, color.desc.view_info.base_level,
		     color.desc.view_info.base_layer, 1}, {rect.left, rect.top, 0},
		    {static_cast<uint32_t>(rect.right - rect.left),
		     static_cast<uint32_t>(rect.bottom - rect.top), 1}};
		buffer.EndRendering();
		const auto command = buffer.Handle();
		source.Transit(source.TransferSrcLayout(), vk::AccessFlagBits2::eTransferRead,
		               {}, command);
		destination.Transit(destination.TransferDstLayout(),
		                    vk::AccessFlagBits2::eTransferWrite, {}, command);
		command.copyImage(source.backing.image, source.TransferSrcLayout(),
		                  destination.backing.image, destination.TransferDstLayout(),
		                  1, &region);
	}
	return true;
}

bool RecordsNoMipStats(const ShaderStageRuntime& stage) {
	if (stage.module == nullptr || stage.module->plain == nullptr || stage.resources == nullptr) {
		return false;
	}
	const auto& images = stage.module->info.info.images;
	const auto& values = stage.resources->images;
	for (uint32_t i = 0; i < images.size() && i < values.size(); i++) {
		if (!images[i].heap && images[i].table_capacity == 0u && values[i].dword_count >= 8u &&
		    LodStatsReport::HasCounter(values[i].dwords.data())) {
			return false;
		}
	}
	return true;
}

static bool DrawOnlyChangesPicture(RenderContext& context, const DrawRenderState& state,
                                   const DrawTargets&                     targets,
                                   std::span<const ShaderVertexInputInfo> vertex_stages) {
	const auto writes_memory = [](const ShaderStageRuntime& stage) {
		if (stage.module == nullptr) {
			return true;
		}
		const auto& program = stage.module->info;
		return program.has_address_writes ||
		       std::ranges::any_of(program.info.buffers,
		                           [](const auto& buffer) { return buffer.written; }) ||
		       std::ranges::any_of(program.info.images,
		                           [](const auto& image) { return image.written; });
	};
	if (context.GetOcclusionQueries().Counting()) {
		return false;
	}
	for (const auto& stage: vertex_stages) {
		if (writes_memory(stage.stage)) {
			return false;
		}
	}
	if (state.ps_active && writes_memory(state.ps_input_info.stage)) {
		return false;
	}
	for (uint32_t i = 0; i < targets.color_count; i++) {
		if (!targets.colors[i].desc.info.IsTiled()) {
			return false;
		}
	}
	return !static_cast<bool>(targets.depth.image_id) || targets.depth.desc.info.IsTiled();
}

static uint64_t DrawTemplateKey(uint64_t resource_key, const void* pipeline, const DrawTargets& targets) {
	std::array<uint64_t, 2 + RENDER_COLOR_ATTACHMENTS_MAX + 1> words {};
	size_t                                                     count = 0;
	words[count++] = resource_key;
	words[count++] = reinterpret_cast<uint64_t>(pipeline);
	for (uint32_t i = 0; i < targets.color_count; i++) {
		words[count++] = targets.colors[i].image_id.index;
	}
	words[count++] = targets.depth.image_id ? targets.depth.image_id.index + 1u : 0u;
	const auto key = XXH3_64bits(words.data(), count * sizeof(uint64_t));
	return key != 0 ? key : 1;
}

static uint64_t DrawStateTemplateKey(uint64_t state_key, const DrawTargets& targets, const DrawRenderState& state) {
	std::array<uint64_t, 6 + RENDER_COLOR_ATTACHMENTS_MAX + 1> words {};
	size_t                                                     count = 0;
	words[count++] = state_key;
	for (const auto& vertex: state.VertexStages()) words[count++] = vertex.stage.module->id;
	words[count++] = state.ps_active ? state.ps_input_info.stage.module->id : 0u;
	words[count++] = static_cast<uint64_t>(state.topology) | uint64_t {state.primitive_restart_enable} << 32u |
	                 uint64_t {state.ps_plain} << 33u | uint64_t {targets.color_count} << 40u;
	for (uint32_t i = 0; i < targets.color_count; i++) {
		words[count++] = targets.colors[i].image_id.index | uint64_t {targets.colors[i].target_slot} << 32u;
	}
	words[count++] = targets.depth.image_id ? targets.depth.image_id.index + 1u : 0u;
	const auto key = XXH3_64bits(words.data(), count * sizeof(uint64_t));
	return key != 0 ? key : 1;
}


namespace {

// RAGE-native opaque draw PoC state (Phase 3b, DRAW_HOOKUP.md): process-
// lifetime backend/broker for the direct non-indexed triangle-list arm.
// Env-gated by KYTY_NATIVE_BACKEND_DRAW (default off); any failure falls
// back to the frozen bind+EmitDrawPrimitives path with nothing recorded.
struct NativeDrawState {
	// DRAW-UNIFY: shared production stack borrowed from RenderContext when
	// available (compute/swapchain pattern); owned_stack keeps the fallback
	// stack alive otherwise. backing/broker are non-owning pointers into
	// whichever stack is active (same spellings as the old owned
	// unique_ptrs, so the DRAW-S2 record helpers are unchanged). backend is
	// declared after owned_stack so it is destroyed first at exit.
	std::unique_ptr<NativeBackend::ProductionBrokerStack>    owned_stack;
	NativeBackend::ProductionBrokerStack*                    borrowed_stack = nullptr;
	NativeBackend::MemoryTrackerBackingStore*                backing = nullptr;
	NativeBackend::ResourceBroker*                           broker = nullptr;
	// LIFETIME-M4 (m2, COMPUTE-S3/SWAP-S3 parity): snapshot of the
	// adopted stack's timeline_valid() at adoption (borrowed:
	// shared->timeline_valid(); owned fallback:
	// owned_stack->timeline_valid()). Recorded only, never gated on:
	// NativeDrawRecord uses broker DeclareUsage/Acquire (BeginPass)
	// and the abstract broker mint in EndPass, but never
	// signals/waits an ITimeline (no SignalPoint/WaitFor/AcceptHandoff
	// and no LastSyncPoint consumption -- the mint is discarded), so
	// timeline validity never gates adoption or recording today
	// (draw is broker-only like compute). It is the fail-closed gate
	// point for a future timeline mapping; see
	// NativeDrawTimelineUsable() and the adoption site in
	// NativeDrawEnsure(). Refreshed (value only) by
	// NativeDrawBorrowedStackCurrent() once stack identity is
	// verified; cleared with borrowed_stack on reset/fail paths.
	bool                                                      timeline_usable = false; // LIFETIME-M4 (m2)
	std::unique_ptr<NativeBackend::VulkanBackend>             backend;
	// VkDevice the backend was built for (0 = none); part of the adoption
	// identity revalidated in NativeDrawEnsure, so a recreated
	// RenderContext/device can never be paired with a stale backend.
	std::uintptr_t                                           device_tag = 0;
	bool                                                      tried = false;
	bool                                                      failed = false;
	std::mutex                                                mutex;
	struct TargetKey {
		std::uint64_t address = 0;
		std::uint64_t size = 0;
		auto operator<=>(const TargetKey&) const = default;
		bool operator==(const TargetKey&) const = default;
	};
	struct HandleEntry {
		NativeBackend::ResourceHandle handle{};
		std::uint64_t                 last_use = 0;
	};
	// DRAW-S2: bound on cached target handles (evict least-recently-used;
	// see NativeDrawMakeRoomForHandle). 256 >> the <=9 targets of one draw
	// and matches the native_backend stored-steps cap precedent.
	static constexpr size_t kMaxHandles = 256;
	std::map<TargetKey, HandleEntry> handles;
	uint64_t                         handle_sequence = 0; // LRU stamp counter, under mutex
	// Borrowed-pointer note (DRAW-UNIFY, SWAP-S2 pattern): backing/broker
	// may point into a RenderContext-owned stack that dies while this
	// process-static state survives, so they are NOT stable like the old
	// owned trio: NativeDrawEnsure revalidates the adoption identity
	// (borrowed_stack pointer first, via the live RenderContext, never
	// dereferencing the borrowed stack) on every entry and resets +
	// recreates on mismatch before any broker/backing use. The only other
	// raw capture is backend.get() in the RecordRaw replay lambda in
	// NativeDrawRecord; a backend reset therefore happens only here,
	// under state.mutex, outside any pass, at RenderContext re-entry
	// (previous recordings already submitted). The adopted backing/broker
	// pointers are null-rechecked per record there.
};

NativeDrawState& NativeDrawStateInstance() {
	static NativeDrawState state;
	return state;
}

// LIFETIME-M4 (m2, COMPUTE-S3/SWAP-S3 parity): the single gate for any
// future handoff arming on the draw path. Callers must fail closed when
// this is false; today no ITimeline signal/wait/handoff exists here, so
// it is consulted only at adoption (to log broker-only mode) and
// deliberately not an adoption or Record condition.
[[nodiscard]] static bool NativeDrawTimelineUsable(const NativeDrawState& state) noexcept { // LIFETIME-M4 (m2)
	return state.timeline_usable; // LIFETIME-M4 (m2)
}

// DRAW-S2 destroy sequence for one cached handle, exact BROKER-S2 order
// (BufferCache::NotifyBrokerRangeDestroyed): InvalidateBackingResource ->
// UnregisterGuestRange -> PruneDetachedOverlay on handle.backing_id.
// Result codes are ignored, as at the BROKER-S2 sites: an already
// invalidated/unregistered/pruned entry is precisely the stale case this
// runs for. Caller holds state.mutex; broker/backing mutexes are leaves
// here (no nested acquisition, no call back into this file's state).
static void NativeDrawDestroyHandle(NativeDrawState& state, const NativeBackend::ResourceHandle& handle) {
	if (!handle.valid()) return;
	const std::uint64_t backing_id = handle.backing_id;
	if (state.broker != nullptr) (void)state.broker->InvalidateBackingResource(backing_id);
	if (state.backing != nullptr) (void)state.backing->UnregisterGuestRange(backing_id);
	if (state.broker != nullptr) (void)state.broker->PruneDetachedOverlay(backing_id);
}

// DRAW-S2 map bound: evict least-recently-used entries (with the destroy
// sequence above) until a new registration fits. Never evicts a handle in
// `in_use` (targets of the draw currently being built) nor a handle the
// broker reports held (ref_count != 0 or mid-handoff), and evicts nothing
// while a pass is active. Handles are otherwise borrowed per draw only:
// NativeDrawRecord holds state.mutex and the broker tokens from
// BeginPass(Acquire) to EndPass(Release) within one call, and the
// RecordRaw replay lambda captures no handle, so between draws every
// cached handle has ref_count == 0 and eviction cannot disturb a
// recorded draw. Returns false when no victim is evictable; the caller
// then takes the existing fallback instead of growing the map.
static bool NativeDrawMakeRoomForHandle(NativeDrawState& state,
                                        std::span<const NativeDrawState::TargetKey> in_use) {
	if (state.backend != nullptr && state.backend->InPass()) {
		return state.handles.size() < NativeDrawState::kMaxHandles;
	}
	while (state.handles.size() >= NativeDrawState::kMaxHandles) {
		auto victim = state.handles.end();
		for (auto it = state.handles.begin(); it != state.handles.end(); ++it) {
			if (std::find(in_use.begin(), in_use.end(), it->first) != in_use.end()) continue;
			if (state.broker != nullptr) {
				const auto info = state.broker->Lookup(it->second.handle);
				if (info.has_value() && (info->ref_count != 0 || info->in_handoff)) continue;
			}
			if (victim == state.handles.end() || it->second.last_use < victim->second.last_use) {
				victim = it;
			}
		}
		if (victim == state.handles.end()) return false;
		const auto handle = victim->second.handle;
		state.handles.erase(victim);
		NativeDrawDestroyHandle(state, handle);
	}
	return true;
}

// DRAW-UNIFY (SWAP-S2 borrowed-stack revalidation, pointer-identity
// first): the borrowed stack may have died/been replaced while this
// process-static state survives, so borrowed_stack/backing/broker may
// already dangle. Compare against the CURRENT RenderContext stack first
// and only dereference shared (known-live, context-owned) or owned_stack
// (kept alive by this state) after that compare passes; the broker/
// backing pointer compares also catch a same-address stack replacement.
// The device_tag compare additionally rejects a backend built for a
// previous VkDevice. Caller holds state.mutex.
static bool NativeDrawBorrowedStackCurrent(NativeDrawState& state, RenderContext& context) {
	auto* const shared = context.GetNativeBroker();
	const bool  device_current =
	    state.device_tag == reinterpret_cast<std::uintptr_t>(
	                            static_cast<VkDevice>(context.GetGraphics().device));
	if (state.borrowed_stack != nullptr) {
		const bool current = shared == state.borrowed_stack && shared->valid() && device_current &&
		                     state.broker == shared->broker() && state.backing == shared->backing_store();
		// LIFETIME-M4 (m2): stack identity verified -- refresh the
		// timeline flag (value update only). A timeline-validity change
		// alone never makes the stack non-current, so it cannot churn
		// recreate; it only moves the flag the future gate will consult.
		if (current) state.timeline_usable = shared->timeline_valid(); // LIFETIME-M4 (m2)
		return current;
	}
	if (shared != nullptr && shared->valid()) return false; // owned fallback predates the now-available shared stack: migrate
	if (state.owned_stack == nullptr) return false;
	const bool current = state.owned_stack->valid() && device_current &&
	                     state.broker == state.owned_stack->broker() &&
	                     state.backing == state.owned_stack->backing_store();
	// LIFETIME-M4 (m2): owned-stack identity verified -- refresh value only.
	if (current) state.timeline_usable = state.owned_stack->timeline_valid(); // LIFETIME-M4 (m2)
	return current;
}

bool NativeDrawEnsure(RenderContext& context) {
	auto& graphics = context.GetGraphics();
	auto& state = NativeDrawStateInstance();
	std::lock_guard lock(state.mutex);
	if (state.tried && !state.failed) {
		if (NativeDrawBorrowedStackCurrent(state, context)) return true;
		// Stale adoption: the cached broker/backing pointers no longer
		// belong to the live RenderContext stack (borrowed stack
		// replaced/destroyed, or device changed) and must not be
		// dereferenced -- no broker destroy sequence is possible or
		// needed (the old stack took its registries with it; on the
		// owned-fallback path the stack is ours and dies with the
		// reset below). Drop the handle cache without touching the old
		// broker/backing, reset the backend (its destructor touches
		// only its owned-pipeline lists -- empty for adopted guest
		// pipelines -- and never the broker, so this is safe even when
		// the borrowed broker is already gone) -- except on a different
		// device (LIFETIME-M4): there the tagged device is dead and no
		// destructor may run on it, so the backend is leaked via
		// release() instead of reset() (uniform rule; also guards any
		// future owned pipeline). Then fall through and recreate
		// against the current stack.
		state.handles.clear();
		if (state.device_tag != reinterpret_cast<std::uintptr_t>( // LIFETIME-M4: release only on device mismatch
		        static_cast<VkDevice>(graphics.device))) { // LIFETIME-M4
			(void)state.backend.release(); // LIFETIME-M4: intentional leak -- ~VulkanBackend must never run on the dead device; never dereferenced again
		} else { // LIFETIME-M4: same device -- reset unchanged
			state.backend.reset(); // LIFETIME-M4
		} // LIFETIME-M4
		state.owned_stack.reset();
		state.borrowed_stack = nullptr;
		state.timeline_usable = false; // LIFETIME-M4 (m2: cleared with borrowed_stack on teardown)
		state.backing        = nullptr;
		state.broker         = nullptr;
		state.device_tag     = 0;
		state.tried          = false;
	}
	if (state.tried) return !state.failed;
	state.tried = true;
	const auto fail = [&](const char* what) {
		Log::WriteToConsoleAndLog(
		    fmt::format("rage-native draw: disabled ({}); frozen draw path unchanged\n", what));
		state.failed          = true;
		state.timeline_usable = false; // LIFETIME-M4 (m2: a failed adoption never reports usable)
		return false;
	};
	// Adopt the RenderContext production stack exactly like the compute
	// arm (NativeComputeEnsure); owned form-3 fallback over null queries
	// only when no shared stack exists.
	if (auto* shared = context.GetNativeBroker(); shared != nullptr && shared->valid()) {
		state.borrowed_stack = shared;
		state.backing = shared->backing_store();
		state.broker = shared->broker();
		state.timeline_usable = shared->timeline_valid(); // LIFETIME-M4 (m2, borrowed arm)
	} else {
		state.owned_stack = NativeBackend::CreateProductionBrokerStack(nullptr, nullptr, nullptr);
		if (!state.owned_stack || !state.owned_stack->valid()) return fail("broker stack");
		state.backing = state.owned_stack->backing_store();
		state.broker = state.owned_stack->broker();
		// LIFETIME-M4 (m2, owned-fallback arm): the null-timeline form-3
		// stack reports timeline_valid()==false here. That is recorded,
		// not fatal -- see the gate note below.
		state.timeline_usable = state.owned_stack->timeline_valid(); // LIFETIME-M4 (m2)
	}
	// LIFETIME-M4 (m2): the ONE place a future handoff would arm from
	// this state. TODO(main)/follow-up: when a
	// SignalPoint/WaitFor/AcceptHandoff mapping is added to the draw
	// path, gate NativeDrawRecord entry on
	// NativeDrawTimelineUsable(state) and fail closed (stay on the
	// frozen draw path) when it is false. Verified: Record today only
	// does broker DeclareUsage/Acquire via BeginPass plus the abstract
	// broker mint in EndPass (discarded, never consumed here); no
	// ITimeline signal/wait or handoff is armed, so timeline-invalid
	// adoption proceeds (broker-only mode) and the flag is NOT added
	// to the adoption conditions above: doing so would only fall
	// through to the equally timeline-invalid owned fallback, which
	// draws today.
	if (!NativeDrawTimelineUsable(state)) { // LIFETIME-M4 (m2)
		static bool logged_timeline_unusable = false; // LIFETIME-M4 (m2: once per process, in-file pattern)
		if (!logged_timeline_unusable) {
			logged_timeline_unusable = true;
			Log::WriteToConsoleAndLog(
			    "[kyty-native] draw broker adopted without usable timeline (broker-only mode)\n"); // LIFETIME-M4 (m2)
		}
	}
	const auto device = static_cast<VkDevice>(graphics.device);
	state.device_tag = reinterpret_cast<std::uintptr_t>(device);
	state.backend = std::make_unique<NativeBackend::VulkanBackend>(
	    device, NativeBackend::LoadVulkanDispatch(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr, device),
	    *state.broker);
	if (!state.backend) return fail("backend construction");
	Log::WriteToConsoleAndLog("rage-native draw: native opaque draw arm enabled (KYTY_NATIVE_BACKEND_DRAW)\n");
	return true;
}

bool NativeDrawRecord(CommandBuffer& buffer, const PipelineCache::Pipeline& pipeline, const DrawTargets& targets,
                      const DrawCallInfo& draw, const DrawEmitInfo& emit) {
	auto& state = NativeDrawStateInstance();
	std::lock_guard lock(state.mutex);
	if (state.backing == nullptr || state.broker == nullptr || state.backend == nullptr) return false;
	// LIFETIME-M4 (m1): revalidate the adoption before any
	// broker/backing/backend dereference (same accessor and
	// under-mutex calling convention as NativeDrawEnsure above -- this
	// function takes no lock itself, so no recursive lock). Mismatch
	// only refuses this draw (frozen fallback); the reset/recreate
	// decision stays in NativeDrawEnsure.
	if (!NativeDrawBorrowedStackCurrent(state, buffer.GetContext())) return false; // LIFETIME-M4 (m1)
	static std::atomic<uint32_t> native_draw_stale_logged {0};
	// Adopt the live pipeline (no ownership transfer).
	NativeBackend::GraphicsPipelineDesc desc {};
	desc.pipeline = static_cast<VkPipeline>(pipeline.pipeline);
	desc.layout = static_cast<VkPipelineLayout>(pipeline.pipeline_layout);
	desc.set_layout = static_cast<VkDescriptorSetLayout>(pipeline.descriptor_set_layout);
	desc.color_format = VK_FORMAT_UNDEFINED; // informational only for adopted bundles
	desc.viewport = {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
	desc.scissor = {{0, 0}, {1, 1}};
	struct PipelineIdentity {
		std::uint64_t pipeline = 0, layout = 0, set_layout = 0, fragment_layout = 0;
		std::uint32_t push_stages = 0, flags = 0;
	};
	const PipelineIdentity identity{
	    reinterpret_cast<std::uintptr_t>(desc.pipeline),
	    reinterpret_cast<std::uintptr_t>(desc.layout),
	    reinterpret_cast<std::uintptr_t>(desc.set_layout),
	    reinterpret_cast<std::uintptr_t>(static_cast<VkDescriptorSetLayout>(pipeline.fragment_set_layout)),
	    static_cast<std::uint32_t>(pipeline.push_stages),
	    (pipeline.uses_push_descriptors ? 1u : 0u) | (pipeline.uses_runtime_tables ? 2u : 0u) |
	        (pipeline.split_sets ? 4u : 0u) | (pipeline.uses_image_heap ? 8u : 0u)};
	desc.pipeline_state_hash = XXH3_64bits(&identity, sizeof(identity));
	if (desc.pipeline_state_hash == 0) desc.pipeline_state_hash = 1;
	desc.pass_signature_hash = DrawTemplateKey(0, pipeline.pipeline, targets);
	desc.binding_schema_hash = desc.pipeline_state_hash ^ reinterpret_cast<std::uintptr_t>(desc.set_layout);
	desc.barrier_pattern_hash = 0x9e3779b97f4a7c15ull;
	desc.queue_family = 0;
	desc.device_tag = "adopted";
	desc.driver_tag = "adopted";
	const auto adopted = state.backend->AdoptGraphicsPipeline(desc);
	if (!adopted) return false;
	// Broker-stage render targets (v1: accounting only, see DRAW_HOOKUP.md §4.1).
	NativeBackend::PassDesc pass_desc {};
	pass_desc.id = {1};
	// DRAW-S2: collect targets up front so a stale-handle retry can
	// rebuild the identical usage list, and register/lookup under the
	// map bound. The success path builds the same usages in the same
	// order and records exactly as before.
	struct TargetRef {
		std::uint64_t                          address = 0;
		std::uint64_t                          size = 0;
		bool                                   depth = false;
		NativeBackend::PipelineStageAbstract stage = NativeBackend::PipelineStageAbstract::ColorAttachmentOutput;
	};
	std::vector<TargetRef> target_refs;
	for (std::uint32_t i = 0; i < targets.color_count; ++i) {
		const auto address = targets.colors[i].desc.info.data.address;
		const auto size = static_cast<std::uint64_t>(targets.colors[i].desc.info.data.size);
		if (address == 0 || size == 0) return false;
		target_refs.push_back(
		    {address, size, false, NativeBackend::PipelineStageAbstract::ColorAttachmentOutput});
	}
	if (targets.depth.image_id) {
		const auto address = targets.depth.desc.info.data.address;
		const auto size = static_cast<std::uint64_t>(targets.depth.desc.info.data.size);
		if (address == 0 || size == 0) return false;
		target_refs.push_back(
		    {address, size, true, NativeBackend::PipelineStageAbstract::DepthStencilAttachment});
	}
	std::vector<NativeDrawState::TargetKey> in_use_keys;
	const auto attach = [&](std::uint64_t address, std::uint64_t size, bool depth) {
		const NativeDrawState::TargetKey key{address, size};
		auto it = state.handles.find(key);
		if (it != state.handles.end() &&
		    state.broker->Lookup(it->second.handle).has_value()) {
			it->second.last_use = ++state.handle_sequence;
			in_use_keys.push_back(key);
			return it->second.handle;
		}
		if (it != state.handles.end()) {
			// Cached handle no longer Lookup-live: its range was
			// invalidated/vanished underneath the cache (e.g. a
			// BROKER-S2 exact-match destroy). Drop it with the destroy
			// sequence and re-register once below, instead of failing
			// BeginPass on this target forever.
			const auto stale = it->second.handle;
			state.handles.erase(it);
			NativeDrawDestroyHandle(state, stale);
			if (native_draw_stale_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
				LOGF("rage-native draw: stale handle for addr=0x%010" PRIx64 " size=%" PRIu64
				     " dropped and re-registered\n",
				     address, size);
			}
			it = state.handles.end();
		}
		if (!NativeDrawMakeRoomForHandle(state, in_use_keys)) {
			return NativeBackend::ResourceHandle{};
		}
		NativeBackend::MemoryTrackerBackingStore::GuestRangeDescriptor descriptor {};
		descriptor.vaddr = address;
		descriptor.size = size;
		descriptor.kind = NativeBackend::ResourceKind::Image;
		descriptor.residency = NativeBackend::ResidencyTier::DeviceLocal;
		descriptor.name = depth ? "native.draw.depth" : "native.draw.color";
		const auto backing = state.backing->RegisterGuestRange(std::move(descriptor));
		if (backing == 0) return NativeBackend::ResourceHandle{};
		const auto attached = state.broker->AttachResource(backing);
		if (!attached) return NativeBackend::ResourceHandle{};
		state.handles.emplace(key, NativeDrawState::HandleEntry{attached.value, ++state.handle_sequence});
		in_use_keys.push_back(key);
		return attached.value;
	};
	const auto build_pass = [&]() {
		pass_desc.usages.clear();
		in_use_keys.clear();
		for (const auto& ref: target_refs) {
			const auto handle = attach(ref.address, ref.size, ref.depth);
			if (!handle.valid()) return false;
			pass_desc.usages.push_back({handle, NativeBackend::AccessMode::Write, ref.stage});
		}
		return true;
	};
	if (!build_pass()) return false;
	if (!state.backend->BeginPass(pass_desc)) {
		// DRAW-S2: retry once only when a cached handle went stale
		// between the Lookup above and BeginPass/Acquire (state.mutex
		// does not stop the broker stack's own destroy notification).
		// Unrelated failures keep the existing fallback and must not
		// destroy still-live entries.
		if (state.backend->InPass()) return false;
		bool dropped_stale = false;
		for (const auto& ref: target_refs) {
			const NativeDrawState::TargetKey key{ref.address, ref.size};
			auto it = state.handles.find(key);
			if (it == state.handles.end()) continue;
			if (state.broker->Lookup(it->second.handle).has_value()) continue;
			const auto stale = it->second.handle;
			state.handles.erase(it);
			NativeDrawDestroyHandle(state, stale);
			dropped_stale = true;
		}
		if (!dropped_stale) return false;
		(void)state.broker->ClearPassUsage(pass_desc.id);
		if (!build_pass()) return false;
		if (!state.backend->BeginPass(pass_desc)) return false;
	}
	struct BoundDraw {
		NativeBackend::VulkanBackend* backend = nullptr;
		VkPipeline                    pipeline = VK_NULL_HANDLE;
		VkPipelineLayout              layout = VK_NULL_HANDLE;
		bool                          indexed = false;
		std::uint32_t                 count = 0, instance_count = 0, first = 0, first_instance = 0;
		int32_t                       vertex_offset = 0;
	};
	const BoundDraw bound{state.backend.get(), desc.pipeline, desc.layout, draw.indexed, draw.index_count,
	                      draw.instance_count, static_cast<std::uint32_t>(emit.vertex_offset),
	                      emit.first_instance, emit.vertex_offset};
	// LIFETIME-M1: RecordRaw stores `bound` BY VALUE in the CommandStream
	// chunk and runs it later on the scheduler thread. bound already
	// holds pipeline/layout as handle VALUES copied from desc at record
	// time (never references into the guest PipelineCache entry), plus
	// backend* and the draw scalars. What the native path lacked vs the
	// frozen path (vk_buffer.bindPipeline in ExecutePreparedDraw, which
	// pins inside CommandRecorder::bindPipeline) is the lifetime pin:
	// take it now so pipeline-cache destroy paths that consult
	// StreamPipelinePinned cannot destroy this guest pipeline while the
	// stream segment is unsubmitted. backend* residual invariant, as
	// for compute: owned by process-static state, reset only in
	// NativeDrawEnsure under state.mutex at RenderContext re-entry after
	// prior recordings were submitted (drain-before-reentry; state.mutex
	// covers recording here, not scheduler replay). DrawBoundReplay needs
	// `this` (dispatch/template validation), so backend* cannot be
	// removed without editing vulkanBackend (out of scope here).
	// LIFETIME-FIX3 MAJOR-1: the LIFETIME-M1 form pinned here and released
	// inside the replay lambda -- i.e. while the draw was being recorded
	// into the replay command buffer, BEFORE the segment submit -- so a
	// pipeline-cache destroy between replay and submit could free the
	// pipeline under the submitted work. Stream mode (recorder not
	// direct, CommandRecorder::IsDirect) now emits a real BindRecord via
	// bindPipeline BEFORE RecordRaw instead: that pins at record time,
	// Replay pushes the handle into segment_pins, and the scheduler
	// unpins it only after SubmitRecorded -- the same post-submit
	// lifetime the frozen bindPipeline path gets. The extra bind is
	// semantics-neutral: DrawBoundReplay re-binds the identical pipeline
	// at replay and ReplayBindState then holds that same value (graphics
	// bind point) for re-emission on a fresh buffer, so no other state
	// is polluted. Direct mode keeps Pin + lambda-unpin (RecordRaw runs
	// the lambda immediately, so the pair stays balanced).
	// BUILD-FIX-1: kyty_gpu compiles with -fno-exceptions, so allocation
	// failure (pin map insert, RecordSpecial/RecordRaw allocation, EndPass
	// message allocation) is process-fatal (std::terminate/bad_alloc
	// handler) with no cleanup window -- the LIFETIME-FIX3/4/5/6 try/catch
	// unpin/EndPass cleanup was dead code and uncompilable here. The
	// straight-line form below preserves the success path exactly: same
	// pin/bind order, same RecordRaw replay call, direct unpin last in
	// the immediately-run lambda, stream pin transferred to segment_pins
	// via the BindRecord (no unpin in the stream lambda), then the same
	// unconditional EndPass() with its status ignored, then return true.
	const auto recorder = buffer.Handle(); // LIFETIME-FIX3 MAJOR-1
	const bool direct   = recorder.IsDirect(); // LIFETIME-FIX3 MAJOR-1: exact mode query (commandRecorder.h)
	if (direct) { // BUILD-FIX-1
		PinStreamPipeline(pipeline.pipeline); // BUILD-FIX-1: direct mode only, released by the lambda below
		recorder.RecordRaw([bound](vk::CommandBuffer c) { // BUILD-FIX-1: bound by value; runs immediately in direct mode
			if (bound.indexed) {
				bound.backend->DrawIndexedBoundReplay(static_cast<VkCommandBuffer>(c), bound.pipeline, bound.layout,
				                                      bound.count, bound.instance_count, 0, bound.vertex_offset,
				                                      bound.first_instance);
			} else {
				bound.backend->DrawBoundReplay(static_cast<VkCommandBuffer>(c), bound.pipeline, bound.layout,
				                               bound.count, bound.instance_count, bound.first,
				                               bound.first_instance);
			}
			UnpinStreamPipeline(vk::Pipeline {bound.pipeline}); // BUILD-FIX-1: last step, balances the pin above
		}); // BUILD-FIX-1
	} else { // BUILD-FIX-1
		recorder.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline.pipeline); // BUILD-FIX-1: pins + BindRecord, unpinned post-submit via segment_pins
		recorder.RecordRaw([bound](vk::CommandBuffer c) { // BUILD-FIX-1: bound by value; stored, replayed on the scheduler thread, no unpin (segment_pins owns the pin until post-submit)
			if (bound.indexed) {
				bound.backend->DrawIndexedBoundReplay(static_cast<VkCommandBuffer>(c), bound.pipeline, bound.layout,
				                                      bound.count, bound.instance_count, 0, bound.vertex_offset,
				                                      bound.first_instance);
			} else {
				bound.backend->DrawBoundReplay(static_cast<VkCommandBuffer>(c), bound.pipeline, bound.layout,
				                               bound.count, bound.instance_count, bound.first,
				                               bound.first_instance);
			}
		}); // BUILD-FIX-1
	} // BUILD-FIX-1
	state.backend->EndPass(); // BUILD-FIX-1: status ignored as on the former success path; no swallow try under -fno-exceptions
	return true; // BUILD-FIX-1
}

} // namespace

void RenderExecutor::ExecutePreparedDraw(CommandBuffer& buffer, const DrawCallInfo& draw,
                                         const DrawRenderState& state, const DrawEmitInfo& emit,
                                         const DrawIndexBufferSource& index_source) {
	auto&      ucfg                     = buffer.GetUserConfig();
	const bool primitive_restart_enable = state.primitive_restart_enable;
	bool       mesh_breadcrumb_recorded = false;
	if (CopyDepthToColor(buffer, draw, emit, state)) {
		return;
	}
	const auto  vertex_stages = state.VertexStages();
	const bool  profiling = Common::FrameProfile::On();
	const auto  failures  = profiling ? Common::FrameProfile::FailureSerial() : 0;
	const bool  tess_patch       = TessellationPatchDraw(ucfg, state);
	const bool  validate_tess    = tess_patch && TessellationIndirectValidation();
	const auto  tess_max_indices = validate_tess
	    ? TessellationMaxIndices(draw, state, index_source)
	    : std::numeric_limits<uint32_t>::max();
	const bool  mesh_active   = state.vertex_info[0].stage.module->info.stage == ShaderType::Mesh;
	const bool  mesh_task     = state.vertex_info[0].stage.module->mesh_task;
	const bool  mesh_as_compute =
	    mesh_active && !m_context.GetGraphics().mesh_shader_enabled;
	const auto& mesh          = state.vertex_info[0].mesh;
	const auto& limits        = m_context.GetGraphics().mesh_shader_properties;
	uint32_t    mesh_groups   = 0;
	if (mesh_active) {
		EXIT_NOT_IMPLEMENTED(mesh.fast_launch && (draw.indexed || primitive_restart_enable));
		static std::atomic_bool restart_warned = false;
		if (primitive_restart_enable && !restart_warned.exchange(true, std::memory_order_relaxed)) {
			std::printf("Warning: primitive restart is not implemented for mesh shaders; "
			            "continuing draw (primitive=%u indexed=%u)\n",
			            static_cast<uint32_t>(ucfg.GetPrimType()), draw.indexed);
		}
		if (mesh.primitives_per_group == 0) {
			EXIT("unsupported mesh draw: primitive=%u indexed=%u restart=%u\n",
			     static_cast<uint32_t>(ucfg.GetPrimType()), draw.indexed, primitive_restart_enable);
		}
	}
	if (mesh_task) {
		EXIT_NOT_IMPLEMENTED(emit.indirect.count > std::min(limits.maxTaskWorkGroupCount[0],
		                                                    limits.maxTaskWorkGroupTotalCount));
	} else if (mesh_active) {
		const auto primitives = mesh.InputPrimitiveCount(draw.index_count);
		if (primitives == 0 || draw.instance_count == 0) {
			return;
		}
		mesh_groups        = (primitives - 1u) / mesh.primitives_per_group + 1u;
		const auto max_group_x = mesh_as_compute
		    ? m_context.GetGraphics().physical_device_properties.limits.maxComputeWorkGroupCount[0]
		    : limits.maxMeshWorkGroupCount[0];
		if (!mesh_as_compute && (mesh_groups > max_group_x ||
		                         mesh_groups > limits.maxMeshWorkGroupTotalCount)) {
			EXIT("mesh draw exceeds host workgroup limits: %ux%u\n", mesh_groups,
			     draw.instance_count);
		}
		// The compute fallback dispatches (groups, instances, 1) and checks the X/Y
		// and total workgroup bounds in its own path, logging a skipped draw
		// instead of aborting emulation.
	}

	const bool mesh_exports_layer =
	    mesh_active &&
	    std::ranges::any_of(state.vertex_info[0].stage.module->info.info.outputs,
	                        [](const auto& output) {
		                        return output.kind == ShaderRecompiler::IR::StageOutputKind::Layer;
	                        });
	uint32_t render_layers = std::numeric_limits<uint32_t>::max();
	// A layered draw may only route primitives to layers present in every
	// attachment: the window is the intersection of the attachment views,
	// [max(base_layer_i), min(base_layer_i + layer_count_i)). render_layers keeps
	// the old minimum count for the native layer-splitting path.
	uint32_t     layer_window_base = 0;
	uint64_t     layer_window_end  = std::numeric_limits<uint64_t>::max();
	bool         have_layer_view  = false;
	const auto note_layer_view = [&](const auto& view) {
		have_layer_view   = true;
		render_layers     = std::min(render_layers, view.layer_count);
		layer_window_base = std::max(layer_window_base, view.base_layer);
		// Both fields are 32-bit, so the sum cannot wrap in 64-bit arithmetic.
		layer_window_end = std::min(layer_window_end,
		                            uint64_t {view.base_layer} + uint64_t {view.layer_count});
	};
	for (uint32_t i = 0; i < m_draw_targets->color_count; i++) {
		note_layer_view(m_draw_targets->colors[i].desc.view_info);
	}
	if (m_draw_targets->depth.image_id) {
		note_layer_view(m_draw_targets->depth.desc.view_info);
	}
	if (!have_layer_view) {
		render_layers     = 1u;
		layer_window_base = 0u;
		layer_window_end  = 1u;
	}
	const bool layer_window_valid = layer_window_end > layer_window_base;
	const uint32_t layer_window_count = layer_window_valid
	    ? static_cast<uint32_t>(std::min<uint64_t>(layer_window_end - layer_window_base,
	                                               std::numeric_limits<uint32_t>::max()))
	    : 1u;
	const bool layered_draw = mesh_exports_layer &&
	    (render_layers > 1u || layer_window_base != 0u || !layer_window_valid);
	const uint32_t max_mesh_layers   = limits.maxMeshOutputLayers;
	// The readback VS ignores layer/clip/cull outputs; native layer windows only
	// apply to the real mesh pipeline.
	bool           split_mesh_layers =
	    !mesh_as_compute && mesh_exports_layer && render_layers > max_mesh_layers;
	if (split_mesh_layers) {
		EXIT_IF(max_mesh_layers == 0u);
		const auto& mesh_program = state.vertex_info[0].stage.module->info;
		const bool  mesh_writes_memory =
		    mesh_program.has_address_writes || mesh_program.info.uses_gds ||
		    std::ranges::any_of(mesh_program.info.buffers, [](const auto& b) { return b.written; }) ||
		    std::ranges::any_of(mesh_program.info.images, [](const auto& img) { return img.written; });
		const char* whole = m_draw_targets->depth.image_id ? "it has a depth target"
		                    : mesh_writes_memory          ? "its mesh shader writes memory"
		                                                  : nullptr;
		if (whole != nullptr) {
			split_mesh_layers = false;
			static std::atomic_bool logged = false;
			if (!logged.exchange(true, std::memory_order_relaxed)) {
				std::printf("mesh layer windows: a draw of %u layers above the host limit of %u runs whole, since %s "
				            "(hash=0x%016" PRIx64 ")\n",
				            render_layers, max_mesh_layers, whole, mesh_program.shader_hash);
			}
		}
	}

#if defined(ANYPS5_KYTY)
	if (state.ps_active && state.ps_input_info.target_packed_blend_mask != 0u) {
		m_draw_resource_key = 0;
	}
#endif
	std::array<const ShaderStageRuntime*, 4> stage_runtimes {};
	for (uint32_t i = 0; i < vertex_stages.size(); i++) {
		stage_runtimes[i] = &state.vertex_info[i].stage;
	}
	const uint32_t runtime_count = static_cast<uint32_t>(vertex_stages.size()) + (state.ps_active ? 1u : 0u);
	if (state.ps_active) {
		stage_runtimes[runtime_count - 1] = &state.ps_input_info.stage;
	}
	const auto    runtimes        = std::span {stage_runtimes.data(), runtime_count};
	const bool    state_templates = DrawStateTemplatesEnabled();
	uint64_t      template_key    = 0;
	DrawTemplate* draw_template   = nullptr;
	DrawTemplate* state_template  = nullptr;
	if (state_templates && m_draw_resource_key != 0 && !mesh_active && DrawTemplateEligible(runtimes)) {
		template_key = DrawStateTemplateKey(m_draw_resource_key, *m_draw_targets, state);
		if (m_draw_templates != nullptr) {
			state_template = m_draw_templates->Find(template_key);
			if (state_template != nullptr && DrawTemplateStagesMatch(*state_template, runtimes)) {
				draw_template = state_template;
			}
		}
	}

	const bool allow_async =
	    Config::AsyncPipelinesEnabled() && DrawOnlyChangesPicture(m_context, state, *m_draw_targets, vertex_stages) &&
	    !SmallColorTargetDraw(buffer.GetRegisters());
	std::vector<PipelineCache::Pipeline*> window_pipelines;
	PipelineCache::Pipeline*              pipeline_ptr = nullptr;
	if (split_mesh_layers) {
		Common::SkipLog::Request(0);
		bool all_ready = true;
		for (uint32_t base = 0; base < render_layers; base += max_mesh_layers) {
			const uint32_t count           = std::min(max_mesh_layers, render_layers - base);
			auto* const    window_pipeline = m_context.GetPipelineCache().GetGraphicsPipeline(
			    buffer, state, *m_draw_targets, allow_async, false, false, {base, count});
			if (window_pipeline == nullptr) {
				all_ready = false;
			}
			window_pipelines.push_back(window_pipeline);
		}
		if (!all_ready) {
			Common::SkipLog::LostAfterLookup(Common::SkipLog::Kind::Draw,
			                                 state.vertex_info[0].stage.module->info.shader_hash);
			return;
		}
		pipeline_ptr = window_pipelines.front();
	} else {
		pipeline_ptr = m_prepared_graphics_pipeline;
		if (pipeline_ptr == nullptr && state_template != nullptr) {
			pipeline_ptr = static_cast<PipelineCache::Pipeline*>(state_template->pipeline);
		}
		if (pipeline_ptr == nullptr) {
			Common::SkipLog::Request(0);
			pipeline_ptr = m_context.GetPipelineCache().GetGraphicsPipeline(buffer, state, *m_draw_targets, allow_async);
		}
		if (pipeline_ptr == nullptr) {
			const auto* stage = state.ps_active ? state.ps_input_info.stage.module : state.vertex_info[0].stage.module;
			Common::SkipLog::LostAfterLookup(Common::SkipLog::Kind::Draw, stage != nullptr ? stage->info.shader_hash : 0);
			return;
		}
	}
	auto& pipeline = *pipeline_ptr;
	if (pipeline.uses_image_heap) {
		template_key   = 0;
		draw_template  = nullptr;
		state_template = nullptr;
	}

	uint64_t index_begin = 0;
	uint64_t index_end   = 0;
	if (mesh_active && draw.indexed) {
		const auto size = static_cast<uint64_t>(draw.index_count) * index_source.guest_element_size;
		index_begin     = index_source.address & ~uint64_t {3};
		index_end       = (index_source.address + size + 3u) & ~uint64_t {3};
	}
	std::array<PreparedBindings*, 4> descriptor_stages {};
	uint32_t                         stage_count = 0;
	if (!state_templates && !split_mesh_layers && m_draw_resource_key != 0 &&
	    !pipeline.uses_image_heap && DrawTemplateEligible(runtimes)) {
		template_key  = DrawTemplateKey(m_draw_resource_key, pipeline_ptr, *m_draw_targets);
		draw_template = FindDrawTemplate(template_key, runtimes);
	}
	const auto draw_words =
	    ShaderDrawWords::Of(state.ps_active ? &state.ps_input_info : nullptr, &state.vertex_info[0]);
	for (uint32_t i = 0; i < vertex_stages.size(); i++) {
		auto& vertex = GraphicsStageBindings(state.vertex_info[i].stage);
		if (draw_template != nullptr) {
			PrepareBindingsFromTemplate(state.vertex_info[i].stage, draw_template->stages[i], vertex);
		} else {
			PrepareBindings(state.vertex_info[i].stage, vertex);
		}
		CompleteShaderData(vertex, buffer.GetRegisters().GetUserClipPlanes(), draw_words);
		descriptor_stages[stage_count++] = &vertex;
	}
	PreparedBindings* pixel = nullptr;
	if (state.ps_active) {
		pixel = &GraphicsStageBindings(state.ps_input_info.stage);
		if (draw_template != nullptr) {
			PrepareBindingsFromTemplate(state.ps_input_info.stage, draw_template->stages[stage_count], *pixel);
		} else {
			PrepareBindings(state.ps_input_info.stage, *pixel);
		}
		CompleteShaderData(*pixel, {}, draw_words);
		descriptor_stages[stage_count++] = pixel;
	}
	const auto stages = std::span {descriptor_stages.data(), stage_count};
	PrepareGraphicsBindings(stages, std::span {m_draw_targets->colors, m_draw_targets->color_count});
	// MESH-SHADOW (L3-C4 Step 1, classification ONLY): env
	// KYTY_MESHLET_SHADOW=1 (default OFF). One hook here, upstream of all
	// three guest mesh dispatch branches below (split-layer
	// drawMeshTasksEXT, mesh-as-compute vk dispatch + readback, and the
	// native mesh / mesh-task draws in the else branch), so each draw is
	// classified exactly once. This block NEVER suppresses, retargets or
	// otherwise alters the guest dispatch: it reads only already-prepared
	// metadata (shader hashes, dims, bound buffer addresses/sizes -- no
	// guest contents are read) and, on the narrow structurally-identified
	// candidate path only, calls the pure host-side
	// NativeBackend::ValidateMeshletDesc (no Vulkan calls, no record, no
	// allocation). Prior audit (MESHLET.md SS3): guest mesh programs are
	// full transform/cull programs with no separable payload decode, so
	// they must classify as guest buckets, not as native candidates.
	// Draws that never reach here (null-pipeline early return above,
	// zero-primitive early return) never dispatch and are not counted.
	if (mesh_active) {
		static const bool meshlet_shadow_enabled = [] {
			const char* setting = std::getenv("KYTY_MESHLET_SHADOW");
			return setting != nullptr && std::string_view(setting) == "1";
		}();
		if (meshlet_shadow_enabled) {
			using namespace NativeBackend;
			// Bucket indices: 0=guest mesh-as-compute (transform/cull
			// fallback), 2=guest mesh-task, 3=no structural candidate
			// (native mesh without >=3 distinct aligned bound buffers),
			// 32+reject=module verdict per MeshletReject, 50=module
			// accepted a candidate (still shadow: guest dispatch below
			// runs unchanged). Index 1 intentionally unused. MESH-ACT:
			// bucket 0 now also carries the probe verdict in the log line
			// (candidate/module_reject fields); its counter is unchanged.
			static std::atomic<uint64_t> meshlet_shadow_total {0};
			static std::atomic<uint64_t> meshlet_shadow_buckets[64] {};
			static const PreparedBindings meshlet_shadow_empty_stage {};
			const uint64_t              shadow_index = meshlet_shadow_total.fetch_add(1, std::memory_order_relaxed) + 1;
			const PreparedBindings*     mesh_stage   = stage_count > 0 && descriptor_stages[0] != nullptr
			                                               ? descriptor_stages[0]
			                                               : &meshlet_shadow_empty_stage;
			const auto&                 mesh_sources = mesh_stage->buffer_sources;
			MeshletReject module_reject = MeshletReject::None;
			bool          candidate     = false;
			uint32_t      bucket        = 0;
			if (mesh_task) {
				bucket = 2;
			} else {
				// MESH-ACT: a candidate needs, from metadata alone, >=3
				// distinct 4-aligned bound buffers of >=16 B with host
				// handles present and subgroup 64. Role assignment / probe
				// constants below exist solely to let ValidateMeshletDesc
				// reach its provenance check (count_source=Unknown must
				// reject before any capacity/overlap semantics); they
				// assert NOTHING about guest buffer contents or the native
				// payload format. MESH-ACT wiring change: the structural
				// probe now also runs on the mesh-as-compute route (bucket
				// stays 0). Previously that route short-circuited with
				// candidate=0/module_reject=none -- a vacuous default, since
				// on Polaris mesh_as_compute is the only mesh route that
				// occurs and the probe was unreachable. Now candidate=1 on
				// this route means only "the structural probe reached the
				// module"; the expected verdict is
				// module_reject=unproven-count-source (provenance gate in
				// ValidateMeshletDesc, checked after the stride/corners/
				// subgroup probe constants pass), never acceptance. No
				// decode is recorded or compared: guest shaders are full
				// transform/cull programs (MESHLET.md SS3/SS8.4), so format
				// match remains unproven and this is not activation.
				const bool have_handles = mesh_stage->buffers.size() >= 3 &&
				                          mesh_stage->buffers[0].buffer != nullptr &&
				                          mesh_stage->buffers[1].buffer != nullptr &&
				                          mesh_stage->buffers[2].buffer != nullptr;
				const bool distinct_aligned = mesh_sources.size() >= 3 && mesh_sources[0].address != 0 &&
				                              mesh_sources[0].address != mesh_sources[1].address &&
				                              mesh_sources[0].address != mesh_sources[2].address &&
				                              mesh_sources[1].address != mesh_sources[2].address &&
				                              mesh_sources[0].size >= 16 && mesh_sources[1].size >= 16 &&
				                              mesh_sources[2].size >= 16 &&
				                              (mesh_sources[0].address & 3u) == 0 &&
				                              (mesh_sources[1].address & 3u) == 0 &&
				                              (mesh_sources[2].address & 3u) == 0 &&
				                              (mesh_sources[0].size & 3u) == 0 &&
				                              (mesh_sources[1].size & 3u) == 0 &&
				                              (mesh_sources[2].size & 3u) == 0;
				candidate = have_handles && distinct_aligned && mesh.host_subgroup_size == 64u;
				if (candidate) {
					MeshletDesc desc {};
					desc.header_buffer           = static_cast<VkBuffer>(mesh_stage->buffers[0].buffer);
					desc.header_capacity_words   = static_cast<uint32_t>(mesh_sources[0].size / sizeof(uint32_t));
					desc.src_vertex_buffer       = static_cast<VkBuffer>(mesh_stage->buffers[1].buffer);
					desc.src_vertex_capacity_words = static_cast<uint32_t>(mesh_sources[1].size / sizeof(uint32_t));
					desc.src_index_buffer        = static_cast<VkBuffer>(mesh_stage->buffers[2].buffer);
					desc.src_index_capacity_words = static_cast<uint32_t>(mesh_sources[2].size / sizeof(uint32_t));
					desc.dst_vertex_buffer       = desc.src_vertex_buffer;
					desc.dst_vertex_capacity_words = desc.src_vertex_capacity_words;
					desc.dst_index_buffer        = desc.src_index_buffer;
					desc.dst_index_capacity_words = desc.src_index_capacity_words;
					desc.status_buffer           = desc.header_buffer;
					desc.status_capacity_words   = 1;
					desc.meshlet_count           = 0; // deliberately not mesh_groups: never a proven count
					desc.vertex_stride_words     = 1; // probe constant, not a guest claim
					desc.corners                 = 3; // probe constant, not a guest claim
					desc.count_source            = MeshletCountSource::Unknown;
					desc.subgroup_size           = 64;
					module_reject                = ValidateMeshletDesc(desc);
				}
				if (mesh_as_compute) {
					bucket = 0;
				} else if (!candidate) {
					bucket = 3;
				} else {
					bucket = module_reject == MeshletReject::None
					             ? 50u
					             : 32u + static_cast<uint32_t>(module_reject);
				}
			}
			const uint64_t bucket_n = meshlet_shadow_buckets[bucket].fetch_add(1, std::memory_order_relaxed) + 1;
			if (bucket_n <= 8 || shadow_index % 256 == 0) {
				const char* route  = mesh_task ? "mesh-task" : mesh_as_compute ? "mesh-as-compute" : "native-mesh";
				const char* bname  = bucket == 0   ? "guest-mesh-as-compute"
				                     : bucket == 2 ? "guest-mesh-task"
				                     : bucket == 3 ? "no-structural-candidate"
				                     : bucket == 50
				                                 ? "module-accepted-shadow"
				                                 : "module-reject";
				char buf_text[320] = {};
				size_t buf_len     = 0;
				for (uint32_t i = 0; i < std::min<uint32_t>(4u, static_cast<uint32_t>(mesh_sources.size())); ++i) {
					const int written = std::snprintf(buf_text + buf_len, sizeof(buf_text) - buf_len,
					                                  " b%u=0x%016" PRIx64 ":%llu", i,
					                                  static_cast<uint64_t>(mesh_sources[i].address),
					                                  static_cast<unsigned long long>(mesh_sources[i].size));
					if (written <= 0 || static_cast<size_t>(written) >= sizeof(buf_text) - buf_len) break;
					buf_len += static_cast<size_t>(written);
				}
				LOGF("[meshlet-shadow] route=%s bucket=%s candidate=%d module_reject=%s "
				     "hash=0x%016" PRIx64 " ps_hash=0x%016" PRIx64
				     " groups=%u instances=%u indexed=%d index_count=%u indirect_count=%u"
				     " maxv=%u maxp=%u ppg=%u vpg=%u wave=%u subgroup=%u bufs=%zu%s"
				     " idx_addr=0x%016" PRIx64 " idx_elem=%u tick=%llu n=%llu total=%llu\n",
				     route, bname, candidate ? 1 : 0, MeshletRejectName(module_reject),
				     state.vertex_info[0].stage.module->info.shader_hash,
				     state.ps_active ? state.ps_input_info.stage.module->info.shader_hash : uint64_t {0},
				     mesh_groups, draw.instance_count, draw.indexed ? 1 : 0, draw.index_count,
				     emit.indirect.count, mesh.max_vertices, mesh.max_primitives, mesh.primitives_per_group,
				     mesh.vertices_per_group, mesh.wave_size, mesh.host_subgroup_size, mesh_sources.size(),
				     buf_text, static_cast<uint64_t>(index_source.address), index_source.guest_element_size,
				     static_cast<unsigned long long>(m_context.GetCommandScheduler().CurrentTick()),
				     static_cast<unsigned long long>(bucket_n),
				     static_cast<unsigned long long>(shadow_index));
			}
			if (shadow_index % 256 == 0) {
				LOGF("[meshlet-shadow] summary total=%llu guest_mesh_as_compute=%llu "
				     "guest_mesh_task=%llu no_candidate=%llu module_accepted=%llu\n",
				     static_cast<unsigned long long>(shadow_index),
				     static_cast<unsigned long long>(meshlet_shadow_buckets[0].load(std::memory_order_relaxed)),
				     static_cast<unsigned long long>(meshlet_shadow_buckets[2].load(std::memory_order_relaxed)),
				     static_cast<unsigned long long>(meshlet_shadow_buckets[3].load(std::memory_order_relaxed)),
				     static_cast<unsigned long long>(meshlet_shadow_buckets[50].load(std::memory_order_relaxed)));
				for (uint32_t r = 0; r < 18; ++r) {
					const uint64_t n = meshlet_shadow_buckets[32u + r].load(std::memory_order_relaxed);
					if (n != 0) {
						LOGF("[meshlet-shadow] summary module_reject=%s count=%llu\n",
						     MeshletRejectName(static_cast<MeshletReject>(r)),
						     static_cast<unsigned long long>(n));
					}
				}
			}
		}
	}
	if (state.ps_active && AgcDriver::FrameCaptureHook::Active()) {
		using namespace AgcDriver::FrameCaptureHook;
		const auto& program   = state.ps_input_info.stage.module->info;
		const auto& resources = *state.ps_input_info.stage.resources;
		std::vector<Descriptor> descriptors;
		descriptors.reserve(resources.buffers.size() + resources.images.size() + resources.samplers.size());
		for (uint32_t index = 0; index < resources.buffers.size(); ++index) {
			Descriptor descriptor;
			descriptor.kind  = DescriptorKind::Buffer;
			descriptor.index = index;
			descriptor.count = std::min(resources.buffers[index].dword_count, 8u);
			std::copy_n(resources.buffers[index].dwords.begin(), descriptor.count, descriptor.words);
			descriptors.push_back(descriptor);
		}
		for (uint32_t index = 0; index < resources.images.size(); ++index) {
			Descriptor descriptor;
			descriptor.kind  = DescriptorKind::Image;
			descriptor.index = index;
			descriptor.count = std::min(resources.images[index].dword_count, 8u);
			std::copy_n(resources.images[index].dwords.begin(), descriptor.count, descriptor.words);
			descriptors.push_back(descriptor);
		}
		for (uint32_t index = 0; index < resources.samplers.size(); ++index) {
			Descriptor descriptor;
			descriptor.kind  = DescriptorKind::Sampler;
			descriptor.index = index;
			descriptor.count = std::min(resources.samplers[index].dword_count, 8u);
			std::copy_n(resources.samplers[index].dwords.begin(), descriptor.count, descriptor.words);
			descriptors.push_back(descriptor);
		}
		std::vector<Range> ranges;
		ranges.reserve(pixel->buffer_sources.size());
		for (const auto& source: pixel->buffer_sources) {
			ranges.push_back({source.address, source.size});
		}
		OperationState capture;
		capture.operation        = Operation::Draw;
		capture.argsAddress      = emit.indirect.address;
		if (emit.indirect.address != 0) {
			// The recorder copies at most one command. Indexed commands are five
			// dwords; non-indexed commands are four.
			capture.argsBytes = (draw.indexed ? 5u : 4u) * sizeof(uint32_t);
		}
		capture.stage            = 1;
		capture.shaderHash       = program.shader_hash;
		capture.moduleId         = state.ps_input_info.stage.module->id;
		capture.waveSize         = program.wave_size;
		capture.groups           = {draw.index_count, draw.instance_count, 0};
		capture.flags            = draw.indexed ? 1u : 0u;
		capture.descriptors      = descriptors;
		capture.ranges           = ranges;
		capture.userData         = resources.user_data;
		capture.flattenedSrt     = resources.flattened_srt;
		capture.shaderDataDwords = static_cast<uint32_t>(pixel->shader_data.size());
		Emit(capture);
	}
#if defined(ANYPS5_KYTY)
	m_packed_target_slots = 0;
	if (state.ps_active && state.ps_input_info.target_packed_blend_mask != 0u) {
		PreparePackedTargets(buffer, *pixel, state.ps_input_info);
	}
#endif
	const bool template_held =
	    draw_template != nullptr && std::ranges::none_of(stages, [](const PreparedBindings* stage) {
		    return stage->template_stage == nullptr;
	    });
	const bool store_template =
	    template_key != 0 && (draw_template != nullptr ? !template_held : !DrawTemplateRefused(template_key));
	PreparedVertexBuffers vertex_bindings;
	PreparedIndexBuffer   index_binding;
	vk::DeviceAddress     mesh_indices = 0;
	if (!mesh_active) {
		AcquireVertexBuffers(buffer, state.vertex_info[0], vertex_bindings);
		index_binding = PrepareIndexBuffer(buffer, index_source);
	} else if (draw.indexed) {
		const auto [indices, offset] =
		    m_context.GetBufferCache().ObtainRange(index_begin, index_end - index_begin, false);
		mesh_indices = indices->BufferDeviceAddress() + offset + (index_source.address & 3u);
	}
	std::pair<Buffer*, uint64_t> args_buffer {};
	std::pair<Buffer*, uint64_t> count_buffer {};
	if (emit.indirect.address != 0) {
		const auto size = static_cast<uint64_t>(emit.indirect.count - 1) * emit.indirect.stride +
		                  (draw.indexed ? sizeof(vk::DrawIndexedIndirectCommand)
		                                : sizeof(vk::DrawIndirectCommand));
		args_buffer = m_context.GetBufferCache().ObtainRange(emit.indirect.address, size, false);
		EXIT_IF((args_buffer.second & 3u) != 0);
		if (emit.indirect.count_address != 0) {
			count_buffer = m_context.GetBufferCache().ObtainRange(emit.indirect.count_address,
			                                                       sizeof(uint32_t), false);
			EXIT_IF(count_buffer.first == nullptr || (count_buffer.second & 3u) != 0);
		}
	}
	vk::ImageAspectFlags feedback_aspects;
	RenderState rendering_state;
	const bool targets_from_template = template_held && state_template != nullptr &&
	                                   state_template->targets_valid && TakeTemplateTargets(*state_template);
	if (targets_from_template) {
		rendering_state  = state_template->rendering;
		feedback_aspects = state_template->feedback_aspects;
	} else {
		rendering_state = AcquireRenderTargets(buffer, m_draw_targets->colors, m_draw_targets->color_count,
		                                       m_draw_targets->depth, feedback_aspects, stages);
	}
#if defined(ANYPS5_KYTY)
	m_packed_target_slots = 0;
#endif
	const auto& rendering = rendering_state;
	vk::DeviceAddress task_params = 0;
	if (mesh_task) {
		const MeshTaskParams params {
		    .records        = args_buffer.first->BufferDeviceAddress() + args_buffer.second,
		    .index_address  = mesh_indices,
		    .stride         = emit.indirect.stride,
		    .index_size     = index_source.guest_element_size,
		    .index_limit    = draw.index_count,
		    .primitive_size = mesh.InputPrimitiveSize(),
		    .group_step     = mesh.primitives_per_group * mesh.InputPrimitiveStep(),
		    .max_groups     = limits.maxMeshWorkGroupCount[0],
		    .max_instances  = limits.maxMeshWorkGroupCount[1],
		    .max_total      = limits.maxMeshWorkGroupTotalCount,
		};
		auto& stream = m_context.GetBufferCache().GetUtilityBuffer(MemoryUsage::Stream);
		task_params  = stream.BufferDeviceAddress() + stream.Copy(&params, sizeof(params), 8);
	}

	m_context.GetOcclusionQueries().WriteForReaders();
	if (state.ps_active) {
		PrepareDrawRayTracing(m_context, buffer, *pixel);
	}
	auto vk_buffer = buffer.Handle();
	if (!mesh_active) {
		CommitVertexBuffers(vk_buffer, vertex_bindings);
	}
	if (template_held && state_template != nullptr && state_template->commit_valid &&
	    state_template->commit_layout == pipeline.pipeline_layout) {
		CommitTemplateBindings(buffer, pipeline, stages, *state_template);
	} else {
		m_commit_capture =
		    template_held && state_template != nullptr && TemplateCommitsSupported() ? state_template : nullptr;
		CommitBindings(buffer, vk::PipelineBindPoint::eGraphics, pipeline, stages);
		m_commit_capture = nullptr;
	}
	if (store_template) {
		StoreDrawTemplate(template_key, stages);
	}
	if (state_templates && template_key != 0) {
		auto* stored = state_template != nullptr && !store_template ? state_template
		               : m_draw_templates != nullptr                ? m_draw_templates->Find(template_key)
		                                                            : nullptr;
		if (stored != nullptr) {
			stored->pipeline = pipeline_ptr;
			const bool images_held = template_held || (store_template && stored->stage_count == stages.size());
			if (!targets_from_template) {
				if (m_targets_from_memo && images_held) {
					StoreTemplateTargets(*stored, rendering_state, feedback_aspects);
				} else {
					stored->targets_valid = false;
				}
			}
		}
	}
	if (!mesh_active) {
		CommitIndexBuffer(vk_buffer, index_binding);
	}
	using ShaderRecompiler::IR::PushData;
	const bool ancillary = state.ps_active && state.ps_input_info.ps_ancillary;
	const auto draw_dwords =
	    PushData::GraphicsDrawDwords(mesh_active, state.ps_input_info.object_primitive_id, ancillary);
	if (draw_dwords != 0) {
		std::array<uint32_t, PushData::DrawDwordCount> draw_data {};
		if (mesh_task) {
			draw_data[0] = static_cast<uint32_t>(task_params);
			draw_data[1] = static_cast<uint32_t>(task_params >> 32u);
		} else if (mesh_active) {
			draw_data = {draw.index_count,
			             static_cast<uint32_t>(emit.vertex_offset),
			             index_source.guest_element_size,
			             static_cast<uint32_t>(mesh_indices),
			             static_cast<uint32_t>(mesh_indices >> 32u),
			             0u};
		} else {
			draw_data[0] = buffer.GetUserConfig().GetObjectId();
		}
		if (ancillary) {
			draw_data[PushData::AncillaryDrawDword] = AncillaryPrimitiveType(ucfg, state, mesh_active);
		}
		vk_buffer.pushConstants(pipeline.pipeline_layout, pipeline.push_stages, 0,
		                        draw_dwords * sizeof(uint32_t), draw_data.data());
	}

	auto& dynamic_state = m_context.GetCommandScheduler().GetDynamicState();
	UpdateGraphicsDynamicState(buffer, dynamic_state, vertex_stages.back(), m_draw_targets->depth,
	                           rendering);
	const bool query_bias = m_context.GetOcclusionQueries().Counting() &&
	                        dynamic_state.BiasTowardViewer(OcclusionCounters::ProxyBiasUnits,
	                                                       OcclusionCounters::ProxyBiasSlope);
	dynamic_state.SetAttachmentFeedbackLoopAspects(feedback_aspects);
	dynamic_state.Commit(m_context.GetGraphics(), vk_buffer);
	dynamic_state.MoveGeneration();

	vk::PipelineStageFlags shader_write_stages = {};
	for (const auto& stage: vertex_stages) {
		if (HasShaderBufferWrites(stage.stage)) {
			shader_write_stages |= ShaderPipelineStages(NativeShaderStage(stage.logical_stage));
		}
	}
	if (state.ps_active && HasShaderBufferWrites(state.ps_input_info.stage)) {
		shader_write_stages |= vk::PipelineStageFlagBits::eFragmentShader;
	}
	if (shader_write_stages && !buffer.HasPendingShaderWrites()) {
		buffer.EndRendering();
		ShaderWriteHazardBarrier(vk_buffer, shader_write_stages);
	}
	if (GpuBreadcrumbs::PerOperation()) {
		for (const auto* runtime: runtimes) {
			const auto& module = *runtime->module;
			GpuBreadcrumbs::NoteProgram(state.ps_plain && module.info.stage == ShaderType::Pixel && module.plain ? *module.plain : module);
		}
	}
	if (split_mesh_layers) {
		auto&      cache = m_context.GetTextureCache();
		const auto rows  = mesh_task
		                       ? 0u
		                       : MeshDrawSplit::RowsPerDraw(limits.maxMeshWorkGroupCount[1],
		                                                    limits.maxMeshWorkGroupTotalCount, mesh_groups);
		bool       reset_first_instance = false;
		size_t     window_index         = 0;
		m_context.NoteFirstGuestCommand(false);
		for (uint32_t base = 0; base < render_layers; base += max_mesh_layers, window_index++) {
			const uint32_t window_layers    = std::min(max_mesh_layers, render_layers - base);
			auto&          window_pipeline  = *window_pipelines[window_index];
			RenderState    window_rendering = rendering;
			window_rendering.num_layers     = window_layers;
			for (uint32_t i = 0; i < m_draw_targets->color_count; i++) {
				const auto& target = m_draw_targets->colors[i];
				if (window_rendering.color_attachments[target.target_slot].image_view == nullptr) {
					continue;
				}
				auto window_view        = target.desc.view_info;
				window_view.base_layer += base;
				window_view.layer_count = window_layers;
				window_view.type        = target.desc.view_info.type == vk::ImageViewType::e1DArray
				                              ? vk::ImageViewType::e1DArray
				                              : vk::ImageViewType::e2DArray;
				window_rendering.color_attachments[target.target_slot].image_view =
				    cache.FindImageView(target.image_id, window_view);
			}
			buffer.BeginRendering(window_rendering);
			window_pipeline.last_use = PipelineCache::UseClock();
			vk_buffer.bindPipeline(vk::PipelineBindPoint::eGraphics, window_pipeline.pipeline);
			if (mesh_task) {
				uint32_t task_groups = emit.indirect.count;
				if (count_buffer.first != nullptr) {
					m_context.GetBufferCache().ReadMemory(emit.indirect.count_address, sizeof(uint32_t));
					uint32_t gpu_count = 0;
					std::memcpy(&gpu_count, reinterpret_cast<const uint8_t*>(emit.indirect.count_address),
					            sizeof(gpu_count));
					task_groups = std::min(task_groups, gpu_count);
				}
				vk_buffer.drawMeshTasksEXT(task_groups, 1, 1);
			} else {
				MeshDrawSplit::ForEachDraw(draw.instance_count, rows, [&](uint32_t first, uint32_t count) {
					if (first != 0 || reset_first_instance) {
						vk_buffer.pushConstants(window_pipeline.pipeline_layout,
						                        window_pipeline.push_stages,
						                        (PushData::MeshDrawDwordCount - 1u) * sizeof(uint32_t),
						                        sizeof(uint32_t), &first);
						reset_first_instance = false;
					}
					vk_buffer.drawMeshTasksEXT(mesh_groups, count, 1);
				});
				if (draw.instance_count > rows) {
					reset_first_instance = true;
				}
			}
		}
	} else if (mesh_as_compute) {
		using namespace Libs::Graphics::MeshFallback;
		static std::atomic_bool warned_once {false};
		const auto& mesh_outputs = state.vertex_info[0].stage.module->info.info.outputs;
		uint32_t position_and_params = 0;
		uint32_t clip_distances      = 0;
		uint32_t cull_distances      = 0;
		for (const auto& output: mesh_outputs) {
			if (output.kind == ShaderRecompiler::IR::StageOutputKind::Position ||
			    output.kind == ShaderRecompiler::IR::StageOutputKind::Parameter) {
				position_and_params++;
			} else if (output.kind == ShaderRecompiler::IR::StageOutputKind::ClipDistance) {
				clip_distances = std::max(clip_distances, output.index + 1u);
			} else if (output.kind == ShaderRecompiler::IR::StageOutputKind::CullDistance) {
				cull_distances = std::max(cull_distances, output.index + 1u);
			}
		}
		const auto layout = MakeLayout(position_and_params, mesh.max_vertices, mesh.max_primitives,
		                               mesh.output_primitive_size, clip_distances, cull_distances);
		const auto compute_limits = m_context.GetGraphics().physical_device_properties.limits;
		const uint64_t record_total = uint64_t {mesh_groups} * draw.instance_count;
		const bool dispatch_fits = draw.instance_count != 0u &&
		    mesh_groups <= compute_limits.maxComputeWorkGroupCount[0] &&
		    draw.instance_count <= compute_limits.maxComputeWorkGroupCount[1] &&
		    record_total <= uint64_t {compute_limits.maxComputeWorkGroupCount[0]} *
		                        compute_limits.maxComputeWorkGroupCount[1] *
		                        compute_limits.maxComputeWorkGroupCount[2] &&
		    record_total <= std::numeric_limits<uint32_t>::max();
		const uint64_t record_bytes = uint64_t {layout.block_words} * sizeof(uint32_t);
		const bool bytes_fit = layout.block_words != 0u && record_bytes <=
		    (std::numeric_limits<uint64_t>::max() - uint64_t {ControlWords} * sizeof(uint32_t)) /
		        std::max<uint64_t>(record_total, 1u);
		const bool ready = !mesh_task && dispatch_fits && bytes_fit &&
		                   pipeline.mesh_compute_pipeline != nullptr && pipeline.pipeline != nullptr &&
		                   mesh_groups != 0u && layout.block_words != 0u;
		if (!ready) {
			if (!warned_once.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "mesh-as-compute: draw skipped (task/indirect={} groups={} instances={} "
				    "dispatch_fits={} bytes_fit={} pipeline={}). Task payload emulation is not "
				    "available in the compute fallback.\n",
				    mesh_task, mesh_groups, draw.instance_count, dispatch_fits, bytes_fit,
				    pipeline.mesh_compute_pipeline != nullptr));
			}
		} else {
			pipeline.last_use = PipelineCache::UseClock();
			static std::atomic_bool warned_clamp {false};
			const bool capacity_risk = mesh.primitives_per_group > layout.max_primitives ||
			                           mesh.vertices_per_group > layout.max_vertices;
			if (!warned_clamp.exchange(true, std::memory_order_relaxed) && capacity_risk) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "mesh-as-compute: group capacity exceeds record capacity "
				    "(prims {}/{}, verts {}/{}); writer clamps and flags WClamped\n",
				    mesh.primitives_per_group, layout.max_primitives,
				    mesh.vertices_per_group, layout.max_vertices));
			}
			const uint32_t record_count = static_cast<uint32_t>(record_total);
			const uint64_t bytes = uint64_t {ControlWords} * sizeof(uint32_t) +
			                       record_total * record_bytes;
			uint64_t mesh_layout_hash = 0;
			if (GpuBreadcrumbs::Enabled()) {
				const uint32_t layout_words[] {layout.vertex_words, layout.max_vertices,
				                               layout.max_primitives, layout.corners,
				                               layout.vertex_base, layout.primitive_base,
				                               layout.block_words};
				mesh_layout_hash = XXH3_64bits(layout_words, sizeof(layout_words));
			}
			auto&          stream = m_context.GetBufferCache().GetUtilityBuffer(MemoryUsage::Stream);
			// Non-waiting: a wrap here must not submit the tick mid-record, which would
			// split the per-draw state already recorded above. If the ring is full,
			// skip this draw instead of risking a mid-record submit.
			auto [mapped, offset] = stream.Map(bytes, 256, false);
			if (mapped == nullptr) {
				Log::WriteToConsoleAndLog(
				    "mesh-as-compute: record buffer allocation failed (stream ring full; draw skipped)\n");
			} else {
				std::array<uint32_t, ControlWords> control {};
				control[CGroupCount]    = mesh_groups;
				control[CInstanceCount] = draw.instance_count;
				control[CMaxLayers]        = layer_window_count;
				control[CMaxViewports]     = std::max<uint32_t>(1u, compute_limits.maxViewports);
				control[CLayerBase]        = layer_window_base;
				control[CLayered]          = layered_draw ? 1u : 0u;
				control[CLayerWindowValid] = layer_window_valid ? 1u : 0u;
				control[CActiveViewports] = std::clamp<uint32_t>(
				    m_context.GetCommandScheduler().GetDynamicState().num_viewports, 1u,
				    control[CMaxViewports]);
				std::memcpy(mapped, control.data(), control.size() * sizeof(uint32_t));
				stream.Commit();
				const auto address = stream.BufferDeviceAddress() + offset +
				                     ControlWords * sizeof(uint32_t);
				std::array<uint32_t, 2> record {static_cast<uint32_t>(address),
				                                static_cast<uint32_t>(address >> 32u)};
				std::array<uint32_t, PushData::MeshDrawDwordCount> mesh_data {
				    draw.index_count, static_cast<uint32_t>(emit.vertex_offset),
				    index_source.guest_element_size, static_cast<uint32_t>(mesh_indices),
				    static_cast<uint32_t>(mesh_indices >> 32u), emit.first_instance};
				buffer.EndRendering();
				CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline, stages);
				vk_buffer.pushConstants(pipeline.pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
				                        PushData::MeshDrawDwordCount * sizeof(uint32_t),
				                        mesh_data.data());
				vk_buffer.pushConstants(pipeline.pipeline_layout, vk::ShaderStageFlagBits::eCompute,
				                        RecordPushOffset, RecordPushSize, record.data());
				vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute,
				                       pipeline.mesh_compute_pipeline);
				// Reserve the download mapping BEFORE recording the dispatch. Use a
				// non-waiting map: if the ring would wrap, allocate a dedicated
				// download buffer instead of submitting the current tick. Submitting
				// here would discard every pipeline/binding/push-constant recorded
				// above and leave the dispatch with no state.
				static std::atomic_bool warned_clamp_flag {false};
				const bool probe_clamp =
				    capacity_risk && !warned_clamp_flag.load(std::memory_order_relaxed);
				const uint64_t probe_bytes = std::min<uint64_t>(record_bytes, 1u << 20u);
				StreamBuffer::Download clamp_download {};
				if (probe_clamp) {
					clamp_download = m_context.GetBufferCache().GetUtilityBuffer(MemoryUsage::Download)
					                     .MapDownload(probe_bytes, 64, false);
				}
				m_context.NoteFirstGuestCommand(false);
				vk_buffer.dispatch(mesh_groups, draw.instance_count, 1u);
				if (probe_clamp && clamp_download.buffer != nullptr) {
					auto download = std::move(clamp_download);
					download.buffer->CopyFrom(buffer, stream,
					                          offset + uint64_t {ControlWords} * sizeof(uint32_t),
					                          download.offset, probe_bytes);
					vk::BufferMemoryBarrier host_read {};
					host_read.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
					host_read.dstAccessMask       = vk::AccessFlagBits::eHostRead;
					host_read.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					host_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					host_read.buffer              = download.buffer->Handle();
					host_read.offset              = download.offset;
					host_read.size                = probe_bytes;
					vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
					                          vk::PipelineStageFlagBits::eHost,
					                          vk::DependencyFlags {}, 0, nullptr, 1, &host_read,
					                          0, nullptr);
					warned_clamp_flag.store(true, std::memory_order_relaxed);
					m_context.GetCommandScheduler().DeferHostOperation(
					    [download = std::move(download), probe_bytes,
					     block_words = layout.block_words]() mutable {
						    download.buffer->Invalidate(download.offset, probe_bytes);
						    const auto* words = reinterpret_cast<const uint32_t*>(download.mapped);
						    const auto group_stride = uint64_t {block_words} * sizeof(uint32_t);
						    if (group_stride == 0) return;
						    for (uint64_t group = 0; group < probe_bytes / group_stride; ++group) {
							    const auto word = group * block_words + WClamped;
							    if (word < probe_bytes / sizeof(uint32_t) && words[word] != 0u) {
								    LOGF("mesh-as-compute: writer clamped group %llu (WClamped set)\n",
								         static_cast<unsigned long long>(group));
								    break;
							    }
						    }
					    });
				}
				if (GpuBreadcrumbs::Enabled()) {
					GpuBreadcrumbs::Entry entry {};
					entry.kind        = GpuBreadcrumbs::Kind::Dispatch;
					entry.tag         = "MeshDispatch";
					entry.tick        = m_context.GetCommandScheduler().CurrentTick();
					entry.submission  = GpuBreadcrumbs::LastSubmissionId();
					entry.flags       = GpuBreadcrumbs::Flag::Mesh |
					                    GpuBreadcrumbs::Flag::MeshAsCompute |
					                    GpuBreadcrumbs::Flag::ComputePipeline |
					                    GpuBreadcrumbs::Flag::MeshCompute;
					entry.shader[0]   = state.vertex_info[0].stage.module->info.shader_hash;
					entry.shader[1]   = mesh_layout_hash;
					entry.dim[0]      = mesh_groups;
					entry.dim[1]      = draw.instance_count;
					entry.dim[2]      = 1u;
					entry.instances   = record_count;
					entry.vertices    = layout.max_vertices;
					entry.indices     = draw.indexed ? draw.index_count : 0u;
					entry.record_bytes = bytes;
					GpuBreadcrumbs::Record(entry);
				}
				// The compute pass writes both the record blocks (read by the vertex
				// shader) and the per-record indirect args (read by the draw engine).
				vk::MemoryBarrier barrier {};
				barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
				barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead |
				                        vk::AccessFlagBits::eIndirectCommandRead;
				vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
				                          vk::PipelineStageFlagBits::eVertexShader |
				                              vk::PipelineStageFlagBits::eDrawIndirect,
				                          vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
				buffer.BeginRendering(rendering);
				vk_buffer.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline.pipeline);
				vk_buffer.pushConstants(pipeline.pipeline_layout, vk::ShaderStageFlagBits::eVertex,
				                        RecordPushOffset, RecordPushSize, record.data());
				// The compute shader wrote one 16-byte indirect command per record
				// (group x instance) into the spare header words of that record block.
				// firstInstance is the linear record index, so gl_InstanceIndex selects
				// the right block for every instance; the guest instance index comes
				// independently from workgroup.y and the pushed firstInstance.
				const auto args_offset = offset + ControlWords * sizeof(uint32_t) +
				                         DrawArgsOffset(layout.block_words, 0);
				const auto args_stride = DrawArgsStride(layout.block_words);
				const bool indirect_args_ok =
				    args_stride >= sizeof(vk::DrawIndirectCommand) &&
				    args_stride <= std::numeric_limits<uint32_t>::max() &&
				    (args_offset % 4u) == 0 && (args_stride % 4u) == 0;
				if (indirect_args_ok) {
					const auto per_call = std::max<uint32_t>(
					    1u, compute_limits.maxDrawIndirectCount);
					for (uint32_t base = 0; base < record_count; base += per_call) {
						const auto count = std::min(per_call, record_count - base);
						vk_buffer.drawIndirect(stream.Handle(), args_offset + base * args_stride,
						                       count, static_cast<uint32_t>(args_stride));
					}
				} else {
					// Defensive fallback only: if the computed args layout is unusable,
					// keep geometry rendering with capacity draws. The readback VS still
					// discards every vertex outside the writer's actual count/cull flags.
					static std::atomic_bool warned_fallback {false};
					if (!warned_fallback.exchange(true, std::memory_order_relaxed)) {
						Log::WriteToConsoleAndLog(fmt::format(
						    "mesh-as-compute: indirect args layout unusable "
						    "(offset={} stride={}); using capacity draw fallback\n",
						    args_offset, args_stride));
					}
					for (uint32_t record_index = 0; record_index < record_count; record_index++) {
						vk_buffer.draw(layout.max_primitives * layout.corners, 1u, 0u, record_index);
					}
				}
				if (GpuBreadcrumbs::Enabled()) {
					GpuBreadcrumbs::Entry entry {};
					entry.kind         = GpuBreadcrumbs::Kind::Draw;
					entry.tag          = "MeshReadback";
					entry.tick         = m_context.GetCommandScheduler().CurrentTick();
					entry.submission   = GpuBreadcrumbs::LastSubmissionId();
					entry.flags        = GpuBreadcrumbs::Flag::Mesh |
					                     GpuBreadcrumbs::Flag::MeshAsCompute |
					                     GpuBreadcrumbs::Flag::Readback;
					if (indirect_args_ok) {
						entry.flags |= GpuBreadcrumbs::Flag::Indirect;
					}
					entry.shader[0]    = state.vertex_info[0].stage.module->info.shader_hash;
					entry.shader[1]    = mesh_layout_hash;
					// dim/vertices are capacity; the indirect args carry actual counts.
					entry.dim[0]       = layout.max_primitives * layout.corners;
					entry.dim[1]       = record_count;
					entry.dim[2]       = 1u;
					entry.instances    = record_count;
					entry.vertices     = layout.max_primitives * layout.corners;
					entry.record_bytes = bytes;
					GpuBreadcrumbs::Record(entry);
				}
				mesh_breadcrumb_recorded = true;
				static std::atomic_bool logged_readback {false};
				if (!logged_readback.exchange(true, std::memory_order_relaxed)) {
					Log::WriteToConsoleAndLog(fmt::format(
					    "mesh-as-compute: first indirect readback groups={} instances={} records={} "
					    "max_primitives={} corners={} capacity_vertices={} bytes={} args_stride={}\n",
					    mesh_groups, draw.instance_count, record_count, layout.max_primitives,
					    layout.corners, layout.max_primitives * layout.corners, bytes, args_stride));
				}
				Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
			}
		}
	} else {
		buffer.BeginRendering(rendering);
		pipeline.last_use = PipelineCache::UseClock();
		static const bool diag_entry_enabled = std::getenv("KYTY_DIAG_COUNT_WORD") != nullptr;
		if (diag_entry_enabled && state.vertex_info[0].stage.module->info.shader_hash == 0x6f9e978243267b71ull) {
			LOGF("E2DIAG family-draw-entry indexed=%d count=%u instances=%u indirect_addr=0x%016" PRIx64
			     " stride=%u topology=%u\n",
			     draw.indexed ? 1 : 0, draw.index_count, draw.instance_count,
			     static_cast<unsigned long long>(emit.indirect.address), emit.indirect.stride,
			     static_cast<unsigned>(state.topology));
		}
		bool native_done = false;
		if (NativeBackend::DrawEnabledFromEnv() &&
		    (!draw.indexed || (index_source.guest_element_size != 0 && index_source.size != 0)) &&
		    emit.indirect.address == 0 &&
		    args_buffer.first == nullptr && !mesh_active && !mesh_task && !tess_patch &&
		    draw.index_count > 0 && draw.instance_count > 0 &&
		    state.topology == vk::PrimitiveTopology::eTriangleList &&
		    ucfg.GetPrimType() == Prospero::PrimitiveType::kTriList && !pipeline.uses_image_heap &&
		    !pipeline.split_sets && m_draw_targets->color_count >= 1 &&
		    rendering.num_color_attachments >= 1 && pipeline.pipeline != nullptr &&
		    pipeline.pipeline_layout != nullptr &&
		    NativeDrawEnsure(m_context)) {
			native_done = NativeDrawRecord(buffer, pipeline, *m_draw_targets, draw, emit);
			if (native_done) {
				m_context.GetCommandScheduler().NoteNativeDraw();
				static std::atomic<uint32_t> native_draw_logged {0};
				if (native_draw_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
					LOGF("rage-native draw: native opaque draw vertices=%u instances=%u indexed=%d\n",
					     draw.index_count, draw.instance_count, draw.indexed ? 1 : 0);
				}
			}
		}
		const bool pipeline_null = pipeline.pipeline == nullptr;
		if (pipeline_null) {
			static std::atomic<uint32_t> null_pipeline_logged {0};
			if (null_pipeline_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
				LOGF("GPU: skipped draw with null pipeline handle (Class H guard)\n");
			}
		}
		if (!native_done && !pipeline_null) {
			m_context.GetCommandScheduler().NotePm4Draw();
			vk_buffer.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline.pipeline);
		}
		m_context.NoteFirstGuestCommand(false);
		if (mesh_task) {
			uint32_t task_groups = emit.indirect.count;
			if (count_buffer.first != nullptr) {
				m_context.GetBufferCache().ReadMemory(emit.indirect.count_address, sizeof(uint32_t));
				uint32_t gpu_count = 0;
				std::memcpy(&gpu_count, reinterpret_cast<const uint8_t*>(emit.indirect.count_address),
				            sizeof(gpu_count));
				task_groups = std::min(task_groups, gpu_count);
			}
			vk_buffer.drawMeshTasksEXT(task_groups, 1, 1);
		} else if (mesh_active) {
			const auto rows = MeshDrawSplit::RowsPerDraw(limits.maxMeshWorkGroupCount[1],
			                                             limits.maxMeshWorkGroupTotalCount, mesh_groups);
			MeshDrawSplit::ForEachDraw(draw.instance_count, rows, [&](uint32_t first, uint32_t count) {
				if (first != 0) {
					vk_buffer.pushConstants(pipeline.pipeline_layout, pipeline.push_stages,
					                        (PushData::MeshDrawDwordCount - 1u) * sizeof(uint32_t),
					                        sizeof(uint32_t), &first);
				}
				vk_buffer.drawMeshTasksEXT(mesh_groups, count, 1);
			});
		} else if (args_buffer.first == nullptr) {
			if (!native_done && !pipeline_null) {
				RenderExecutor::EmitDrawPrimitives(ucfg, vk_buffer, draw, emit.vertex_offset, emit.first_instance,
				                                   tess_max_indices);
			}
		} else if (pipeline_null) {
			// Class H guard: never emit draws with a null pipeline bound.
		} else if (validate_tess) {
			const auto command_size = draw.indexed ? sizeof(vk::DrawIndexedIndirectCommand)
			                                      : sizeof(vk::DrawIndirectCommand);
			uint32_t commands = emit.indirect.count;
			if (count_buffer.first != nullptr) {
				m_context.GetBufferCache().ReadMemory(emit.indirect.count_address, sizeof(uint32_t));
				uint32_t gpu_commands = 0;
				std::memcpy(&gpu_commands,
				            reinterpret_cast<const uint8_t*>(emit.indirect.count_address),
				            sizeof(gpu_commands));
				if (gpu_commands < commands) {
					LOGF("GPU: clamped tessellation indirect commands %u -> %u (guest count buffer)\n",
					     commands, gpu_commands);
					commands = gpu_commands;
				}
			}
			const auto host_limit = std::max<uint32_t>(
			    1u, m_context.GetGraphics().physical_device_properties.limits.maxDrawIndirectCount);
			if (commands > host_limit) {
				LOGF("GPU: clamped tessellation indirect commands %u -> %u (host limit)\n", commands,
				     host_limit);
				commands = host_limit;
			}
			if (emit.indirect.stride == 0u) {
				LOGF("GPU: clamped tessellation indirect commands %u -> 1 (zero stride)\n", commands);
				commands = std::min<uint32_t>(commands, 1u);
			} else if (emit.indirect.stride < command_size) {
				LOGF("GPU: clamped tessellation indirect commands %u -> 1 (stride %u < command %zu)\n",
				     commands, emit.indirect.stride, command_size);
				commands = std::min<uint32_t>(commands, 1u);
			}
			for (uint32_t i = 0; i < commands; ++i) {
				const auto address = emit.indirect.address + uint64_t {i} * emit.indirect.stride;
				if (!args_buffer.first->IsInBounds(address, command_size)) {
					LOGF("GPU: skipped tessellation indirect command %u outside args buffer\n", i);
					break;
				}
				m_context.GetBufferCache().ReadMemory(address, command_size);
				const auto* bytes = reinterpret_cast<const uint8_t*>(address);
				uint32_t count          = 0;
				uint32_t instances      = 0;
				uint32_t first          = 0;
				uint32_t first_instance = 0;
				int32_t  vertex_offset  = 0;
				if (draw.indexed) {
					vk::DrawIndexedIndirectCommand cmd {};
					std::memcpy(&cmd, bytes, sizeof(cmd));
					count          = cmd.indexCount;
					instances      = cmd.instanceCount;
					first          = cmd.firstIndex;
					first_instance = cmd.firstInstance;
					vertex_offset  = cmd.vertexOffset;
				} else {
					vk::DrawIndirectCommand cmd {};
					std::memcpy(&cmd, bytes, sizeof(cmd));
					count          = cmd.vertexCount;
					instances      = cmd.instanceCount;
					first          = cmd.firstVertex;
					first_instance = cmd.firstInstance;
				}
				if (count == 0 || instances == 0) {
					LOGF("GPU: skipped zero-count tessellation indirect command %u\n", i);
					continue;
				}
				// Class R (E3): tessellation bounds the per-command count above
				// but never bounded instances; garbage args (producer skipped,
				// stale buffer) could emit an unbounded instance multiplier.
				// Same sanity bound as EmitValidatedIndirectDraws.
				if (instances > (1u << 16)) {
					LOGF("GPU: skipped tessellation indirect command %u instances %u "
					     "(exceeds sanity bound %u; stale/unwritten args?)\n",
					     i, instances, 1u << 16);
					continue;
				}
				if (count > tess_max_indices) {
					LOGF("GPU: clamped tessellation indirect command %u indices %u -> %u "
					     "(bound %u, patch limit %llu)\n",
					     i, count, tess_max_indices, tess_max_indices,
					     static_cast<unsigned long long>(TessellationPatchDiagnosticCap()));
					count = tess_max_indices;
				}
				if (draw.indexed) {
					vk_buffer.drawIndexed(count, instances, first, vertex_offset, first_instance);
				} else {
					vk_buffer.draw(count, instances, first, first_instance);
				}
			}
		} else {
			// Ordinary indirect draws: validated, geometry-bounded emit
			// (Class R; see EmitValidatedIndirectDraws).
			uint32_t geometry_bound = 0;
			for (uint32_t bi = 0; bi < vertex_bindings.count; ++bi) {
				const auto stride_b = state.vertex_info[0].buffers[bi].stride;
				if (stride_b != 0) {
					const auto cap = static_cast<uint32_t>(vertex_bindings.sizes[bi] / stride_b);
					geometry_bound = geometry_bound == 0 ? cap : std::min(geometry_bound, cap);
				}
			}
			const uint32_t index_capacity = index_source.guest_element_size != 0
			                                    ? static_cast<uint32_t>(index_source.size / index_source.guest_element_size)
			                                    : 0;
			EmitValidatedIndirectDraws(vk_buffer, draw.indexed, args_buffer, count_buffer,
			                           emit.indirect.address, emit.indirect.count_address,
			                           emit.indirect.count, emit.indirect.stride,
			                           geometry_bound, index_capacity,
			                           state.vertex_info[0].stage.module->info.shader_hash,
			                           state.ps_active ? state.ps_input_info.stage.module->info.shader_hash : 0);
		}
	}
	if (profiling && failures == Common::FrameProfile::FailureSerial()) {
		const auto generic = [](const ShaderStageRuntime& stage) {
			return stage.module->info.bindings.generic_graphics;
		};
		if ((state.ps_active && generic(state.ps_input_info.stage)) ||
		    std::ranges::any_of(vertex_stages, generic, &ShaderVertexInputInfo::stage)) {
			Common::FrameProfile::Count(Common::FrameProfile::Counter::GenericServed);
		}
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Draws);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::DrawInstances, draw.instance_count);

	if (!mesh_breadcrumb_recorded && GpuBreadcrumbs::Enabled()) {
		GpuBreadcrumbs::Entry entry {};
		entry.kind       = GpuBreadcrumbs::Kind::Draw;
		entry.tag        = mesh_active ? "DrawMesh" : draw.indexed ? "DrawIndexed" : "Draw";
		entry.tick       = m_context.GetCommandScheduler().CurrentTick();
		entry.submission = GpuBreadcrumbs::LastSubmissionId();
		entry.flags      = draw.indexed ? GpuBreadcrumbs::Flag::Indexed : 0u;
		entry.flags |= state.indirect_draw ? GpuBreadcrumbs::Flag::Indirect : 0u;
		entry.flags |= mesh_active ? GpuBreadcrumbs::Flag::Mesh : 0u;
		entry.flags |= mesh_task ? GpuBreadcrumbs::Flag::MeshTask : 0u;
		entry.flags |= mesh_as_compute ? GpuBreadcrumbs::Flag::MeshAsCompute : 0u;
		entry.flags |= split_mesh_layers ? GpuBreadcrumbs::Flag::LayerSplit : 0u;
		entry.flags |= state.ps_active ? GpuBreadcrumbs::Flag::PixelShader : 0u;
		entry.flags |= pipeline.mesh_compute_pipeline != nullptr ? GpuBreadcrumbs::Flag::MeshCompute : 0u;
		entry.flags |= pipeline.uses_push_descriptors ? GpuBreadcrumbs::Flag::PushDescriptors : 0u;
		entry.flags |= pipeline.uses_image_heap ? GpuBreadcrumbs::Flag::ImageHeap : 0u;
		if (state.vertex_info[0].stage.module != nullptr) {
			entry.shader[0] = state.vertex_info[0].stage.module->info.shader_hash;
		}
		if (state.ps_active && state.ps_input_info.stage.module != nullptr) {
			entry.shader[1] = state.ps_input_info.stage.module->info.shader_hash;
		}
		if (state.vertex_info[1].stage.module != nullptr) {
			entry.shader[2] = state.vertex_info[1].stage.module->info.shader_hash;
		}
		entry.dim[0]     = draw.index_count;
		entry.dim[1]     = mesh_groups;
		entry.dim[2]     = 1u;
		entry.instances  = draw.instance_count;
		entry.vertices   = draw.indexed ? 0u : draw.index_count;
		entry.indices    = draw.indexed ? draw.index_count : 0u;
		GpuBreadcrumbs::Record(entry);
	}

	const auto thin_refuse = [](bool condition, Thin::Refusal refusal) {
		return condition ? Thin::Bit(refusal) : Thin::RefusalMask {0};
	};
	const auto draw_refusals =
	    thin_refuse(vertex_bindings.count != 0, Thin::Refusal::VertexBuffers) |
	    thin_refuse(draw.indexed && index_source.host_data == nullptr, Thin::Refusal::IndexBuffer) |
	    thin_refuse(index_source.host_data != nullptr, Thin::Refusal::CpuConsumed) |
	    thin_refuse(mesh_active, Thin::Refusal::MeshDraw) |
	    thin_refuse(!m_render_targets_reused, Thin::Refusal::Targets);
	ClassifyThinDraw(stages, pipeline, draw_refusals);
	if (!mesh_active) {
		LearnThinDraw(buffer, draw, state, index_source, stages, pipeline, vertex_bindings, rendering_state,
		              feedback_aspects, shader_write_stages, draw_refusals, emit.indirect);
	}

	if (shader_write_stages) {
		buffer.DeferShaderWriteBarrier(shader_write_stages);
		m_shader_write_queue    = m_guest_queue;
		m_shader_write_deferred = true;
	}
	if (query_bias) {
		dynamic_state.SetDepthBiasEnabled(false);
	}
	if (std::exchange(m_table_store, false)) {
		TableStore(buffer, state, state.topology, primitive_restart_enable, rendering, dynamic_state,
		           mesh_active                                                          ? "unstorable: mesh shader"
		           : !draw.indexed                                                      ? "unstorable: not indexed"
		           : emit.indirect.address == 0 && index_source.host_data != nullptr ? "unstorable: host indices"
		           : draw_dwords != 0                                                   ? "unstorable: draw data"
		           : vertex_bindings.count != 0                                         ? "unstorable: vertex buffers"
		                                                                                : nullptr);
	}
}

static std::optional<DrawEmitInfo> ResolveDrawEmit(const HW::UserConfig&        ucfg,
                                                   const ShaderVertexInputInfo& vs,
                                                   DrawOffsetSource             source,
                                                   int32_t                      first_vertex,
                                                   const DrawIndirectArgs&      indirect) {
	if ((indirect.address != 0 || source == DrawOffsetSource::IndirectArgs) &&
	    ucfg.GetIndexOffset() != 0) {
		static std::once_flag warning_once;
		std::call_once(warning_once, [&] {
			Log::WriteToConsoleAndLog(fmt::format(
			    "GPU: indirect draw ignores GE_INDX_OFFSET=0x{:08x}; geometry may be incorrect.\n",
			    ucfg.GetIndexOffset()));
		});
	}
	if (indirect.address != 0) {
		if (!vs.indirect_draw ||
		    ucfg.GetPrimType() == Prospero::PrimitiveType::kQuadListLegacy ||
		    vs.indirect_offsets != indirect.offsets) {
			return std::nullopt;
		}
		return DrawEmitInfo {.indirect = indirect};
	}
	if (source == DrawOffsetSource::IndirectArgs) {
		return DrawEmitInfo {};
	}
	return DrawEmitInfo {static_cast<int32_t>(ucfg.GetIndexOffset()) + first_vertex, 0};
}

namespace {
struct TableNormalDraw {
	RenderExecutor&         executor;
	const DrawIndirectArgs& indirect;
	const bool              indexed;
	const uint64_t          started;
	~TableNormalDraw() { executor.TableNoteNormalDraw(indirect, indexed, started); }
};
}

bool RenderExecutor::DrawIndex(CommandBuffer& buffer, const DrawIndexArgs& args) {
	KYTY_PROFILER_FUNCTION();
	LogLoadingDiagRawIfNeeded(buffer, DrawCallInfo {true, args.index_count, args.instance_count});
	const TableNormalDraw table_normal {*this, args.indirect, true, TableCount::TableSampleStart()};

	EXIT_IF(args.offset_source == DrawOffsetSource::DrawState && args.first_instance != 0);
	m_context.GetCommandScheduler().PopPendingOperations();
	auto& ucfg   = buffer.GetUserConfig();
	auto& sh_ctx = buffer.GetShaders();

	Common::LockGuard lock(m_context.GetMutex());
	if (args.index_count == 0 || (args.instance_count == 0 && args.indirect.address == 0)) {
		return true;
	}
	const ThinOperation thin_operation(
	    *this, args.indirect.address != 0 ? Thin::OperationKind::IndirectDraw : Thin::OperationKind::Draw);

	if (ConsumeMetadataColorOperation(buffer) || DepthStencilCopy(buffer) ||
	    ResolveColorTargets(buffer)) {
		NoteThinRefused(Thin::Refusal::CpuConsumed, false);
		InvalidateRenderTargetMemo();
		ResetBindings();
		return true;
	}

	if (!DrawHasValidVertexShader(sh_ctx)) {
		return true;
	}

	if (graphics_debug_dump_enabled()) {
		LOGF("GraphicsRenderDrawIndex():Shader:\n");
		uc_print("GraphicsRenderDrawIndex():UserConfig:", ucfg);
		hw_print(buffer);

		LOGF("GraphicsRenderDrawIndex():Parameters:\n"
		     "\t index_type_and_size = 0x%08" PRIx32 "\n"
		     "\t index_count         = 0x%08" PRIx32 "\n"
		     "\t index_addr          = 0x%016" PRIx64 "\n"
		     "\t instance_count      = 0x%08" PRIx32 "\n"
		     "\t base_vertex         = 0x%08" PRIx32 "\n"
		     "\t first_instance      = 0x%08" PRIx32 "\n",
		     args.index_type_and_size, args.index_count,
		     reinterpret_cast<uint64_t>(args.index_addr), args.instance_count,
		     static_cast<uint32_t>(args.base_vertex), args.first_instance);
	}

	uc_check(ucfg);

	if (m_context_id == 0 || m_context_id != m_checked_context_id ||
	    graphics_debug_dump_enabled()) {
		hw_check(buffer);
		m_checked_context_id = m_context_id;
	}

	DrawIndexBufferSource index_source {};
	index_source.address = reinterpret_cast<uint64_t>(args.index_addr);
	switch (static_cast<Prospero::IndexType>(args.index_type_and_size)) {
		case Prospero::IndexType::kIndex16: index_source.guest_element_size = 2; break;
		case Prospero::IndexType::kIndex32: index_source.guest_element_size = 4; break;
		case Prospero::IndexType::kIndex8: index_source.guest_element_size = 1; break;
		default: EXIT("unknown index_type_and_size: %u\n", args.index_type_and_size);
	}
	index_source.size                    = static_cast<uint64_t>(args.index_count) * index_source.guest_element_size;
	const bool primitive_restart_enable  = ResolvePrimitiveRestart(buffer, index_source);
	const DrawCallInfo draw {true, args.index_count, args.instance_count};
	const bool thin_indirect_ok =
	    args.indirect.address == 0 ||
	    (args.indirect.count != 0 && ucfg.GetPrimType() != Prospero::PrimitiveType::kQuadListLegacy);
	vk::PrimitiveTopology unused_topology {};
	if (thin_indirect_ok && index_source.guest_element_size != 1 && !graphics_debug_dump_enabled() && !Libs::Graphics::LoadingDiag::Enabled() &&
	    !buffer.GetRegisters().GetRenderControl().copy_depth_to_color && GetDrawTopology(ucfg, unused_topology) &&
	    TryThinDraw(buffer, draw, index_source, args.offset_source, args.base_vertex, primitive_restart_enable,
	                args.indirect)) {
		ResetBindings();
		return true;
	}

	bool  shaders_resolved = false;
	auto& state = AcquireDrawRenderState(ucfg.GetPrimType() == Prospero::PrimitiveType::kPatch,
	                                     shaders_resolved, args.indirect.offsets,
	                                     args.indirect.address != 0);
	state.indirect_offsets = args.indirect.offsets;
	state.indirect_draw    = args.indirect.address != 0;
	if (!GetDrawTopology(ucfg, state.topology)) {
		Common::SkipLog::Lost(Common::SkipLog::Kind::Draw, Common::SkipLog::Cause::UnsupportedTopology, 0);
		return true;
	}

	if (thin_indirect_ok && index_source.guest_element_size != 1 && shaders_resolved &&
	    m_draw_resource_key != 0 && !graphics_debug_dump_enabled() && !Libs::Graphics::LoadingDiag::Enabled() &&
	    !buffer.GetRegisters().GetRenderControl().copy_depth_to_color &&
	    TryThinResolvedDraw(buffer, draw, state, index_source, args.offset_source, args.base_vertex,
	                        primitive_restart_enable, args.indirect)) {
		ResetBindings();
		return true;
	}

	state.primitive_restart_enable = primitive_restart_enable;

	std::vector<uint16_t> expanded_indices;
	if (index_source.guest_element_size == 1) {
		EXIT_NOT_IMPLEMENTED(args.index_addr == nullptr);
		const auto* src = static_cast<const uint8_t*>(args.index_addr);
		expanded_indices.resize(args.index_count);
		for (uint32_t i = 0; i < args.index_count; i++) {
			expanded_indices[i] =
			    state.primitive_restart_enable && src[i] == 0xffu ? 0xffffu : src[i];
		}
		index_source.host_data = expanded_indices.data();
		index_source.size      = expanded_indices.size() * sizeof(uint16_t);
	}

	if (!PrepareDrawRenderState(buffer, shaders_resolved, draw, state)) {
		ResetBindings();
		return true;
	}

	LogDrawStateIfNeeded(buffer, draw, state, *m_draw_targets, args.index_type_and_size, args.index_addr);
	const auto emit = ResolveDrawEmit(ucfg, state.vertex_info[0], args.offset_source,
	                                  args.base_vertex, args.indirect);
	if (emit) {
		ExecutePreparedDraw(buffer, draw, state, *emit, index_source);
	}
	ResetBindings();
	return emit.has_value();
}

bool RenderExecutor::DrawAuto(CommandBuffer& buffer, const DrawAutoArgs& args) {
	KYTY_PROFILER_FUNCTION();
	LogLoadingDiagRawIfNeeded(buffer, DrawCallInfo {false, args.vertex_count, args.instance_count});
	const TableNormalDraw table_normal {*this, args.indirect, false, TableCount::TableSampleStart()};

	EXIT_IF(args.offset_source == DrawOffsetSource::DrawState && args.first_instance != 0);
	m_context.GetCommandScheduler().PopPendingOperations();
	auto& ucfg   = buffer.GetUserConfig();
	auto& sh_ctx = buffer.GetShaders();

	Common::LockGuard lock(m_context.GetMutex());
	if (args.indirect.address == 0 && (args.vertex_count == 0 || args.instance_count == 0)) {
		return true;
	}
	const ThinOperation thin_operation(
	    *this, args.indirect.address != 0 ? Thin::OperationKind::IndirectDraw : Thin::OperationKind::Draw);

	if (ConsumeMetadataColorOperation(buffer) || DepthStencilCopy(buffer) ||
	    ResolveColorTargets(buffer)) {
		NoteThinRefused(Thin::Refusal::CpuConsumed, false);
		InvalidateRenderTargetMemo();
		ResetBindings();
		return true;
	}

	if (!DrawHasValidVertexShader(sh_ctx)) {
		return true;
	}

	if (graphics_debug_dump_enabled()) {
		LOGF("GraphicsRenderDrawIndexAuto():Shader:\n");
		uc_print("GraphicsRenderDrawIndexAuto():UserConfig:", ucfg);
		hw_print(buffer);

		LOGF("GraphicsRenderDrawIndexAuto():Parameters:\n"
		     "\t vertex_count        = 0x%08" PRIx32 "\n"
		     "\t instance_count      = 0x%08" PRIx32 "\n"
		     "\t first_vertex        = 0x%08" PRIx32 "\n"
		     "\t first_instance      = 0x%08" PRIx32 "\n",
		     args.vertex_count, args.instance_count, args.first_vertex, args.first_instance);
	}

	uc_check(ucfg);

	if (m_context_id == 0 || m_context_id != m_checked_context_id ||
	    graphics_debug_dump_enabled()) {
		hw_check(buffer);
		m_checked_context_id = m_context_id;
	}

	const DrawCallInfo draw {false, args.vertex_count, args.instance_count};
	const bool thin_indirect_ok =
	    args.indirect.address == 0 ||
	    (args.indirect.count != 0 && ucfg.GetPrimType() != Prospero::PrimitiveType::kQuadListLegacy);
	vk::PrimitiveTopology unused_topology {};
	if (thin_indirect_ok && !graphics_debug_dump_enabled() && !Libs::Graphics::LoadingDiag::Enabled() &&
	    !buffer.GetRegisters().GetRenderControl().copy_depth_to_color && GetDrawTopology(ucfg, unused_topology) &&
	    TryThinDraw(buffer, draw, {}, args.offset_source, static_cast<int32_t>(args.first_vertex), false,
	                args.indirect)) {
		ResetBindings();
		return true;
	}

	bool  shaders_resolved = false;
	auto& state = AcquireDrawRenderState(ucfg.GetPrimType() == Prospero::PrimitiveType::kPatch,
	                                     shaders_resolved, args.indirect.offsets,
	                                     args.indirect.address != 0);
	state.indirect_offsets = args.indirect.offsets;
	state.indirect_draw    = args.indirect.address != 0;
	if (!GetDrawTopology(ucfg, state.topology)) {
		Common::SkipLog::Lost(Common::SkipLog::Kind::Draw, Common::SkipLog::Cause::UnsupportedTopology, 0);
		ResetBindings();
		return true;
	}
	if (thin_indirect_ok && shaders_resolved && m_draw_resource_key != 0 &&
	    !graphics_debug_dump_enabled() && !Libs::Graphics::LoadingDiag::Enabled() && !buffer.GetRegisters().GetRenderControl().copy_depth_to_color &&
	    TryThinResolvedDraw(buffer, draw, state, {}, args.offset_source, static_cast<int32_t>(args.first_vertex),
	                        false, args.indirect)) {
		ResetBindings();
		return true;
	}
	if (!PrepareDrawRenderState(buffer, shaders_resolved, draw, state)) {
		ResetBindings();
		return true;
	}

	// Log the enriched state before the rect-list skip: the loading draw is a
	// rect-list candidate and the skip path otherwise never reaches the
	// post-prepare diagnostic.
	LogDrawStateIfNeeded(buffer, draw, state, *m_draw_targets, 0, nullptr);
	const bool rect_list = Prospero::IsRectList(ucfg.GetPrimType());
	if (rect_list && state.vertex_info[0].buffers_num == 0 &&
	    state.vertex_info[0].stage.module->info.param_export_mask == 0 &&
	    state.ps_input_info.input_num != 0) {
		if (graphics_debug_dump_enabled()) {
			LOGF("DrawIndexAuto: skipping rect-list draw with no VS param exports and PS inputs: "
			     "ps_inputs=%u ps=0x%016" PRIx64 " es=0x%016" PRIx64 " gs=0x%016" PRIx64 "\n",
			     state.ps_input_info.input_num, sh_ctx.GetPs().ps_regs.data_addr,
			     sh_ctx.GetVs().es_regs.data_addr, sh_ctx.GetVs().gs_regs.data_addr);
		}
		Common::SkipLog::Lost(Common::SkipLog::Kind::Draw, Common::SkipLog::Cause::MissingVertexExports,
		                      state.vertex_info[0].stage.module->info.shader_hash);
		NoteThinRefused(Thin::Refusal::CpuConsumed, false);
		ResetBindings();
		return true;
	}

	LogDrawStateIfNeeded(buffer, draw, state, *m_draw_targets, 0, nullptr);
	const auto emit = ResolveDrawEmit(ucfg, state.vertex_info[0], args.offset_source,
	                                  static_cast<int32_t>(args.first_vertex), args.indirect);
	if (emit) {
		ExecutePreparedDraw(buffer, draw, state, *emit, {});
	}
	ResetBindings();
	return emit.has_value();
}

bool RenderExecutor::ResolveColorTargets(CommandBuffer& buffer) {
	const auto& hw = buffer.GetRegisters();
	if (hw.GetColorControl().mode != 3) {
		return false;
	}

	const auto& src_rt = hw.GetRenderTarget(0);
	const auto& dst_rt = hw.GetRenderTarget(1);
	if (src_rt.base.addr == 0 || dst_rt.base.addr == 0) {
		return false;
	}

	RenderColorInfo src {};
	RenderColorInfo dst {};
	ResolveRenderColorTarget(buffer, src, 0, true, true);
	ResolveRenderColorTarget(buffer, dst, 1, true, true);
	if (src.desc.info.data.address == dst.desc.info.data.address &&
	    src.guest_mip_level == dst.guest_mip_level &&
	    src.guest_array_layer == dst.guest_array_layer) {
		return true;
	}

	auto& cache = m_context.GetTextureCache();
	cache.MarkGpuWritten(dst.image_id);
	auto& source      = cache.GetImage(src.image_id);
	auto& destination = cache.GetImage(dst.image_id);
	destination.Resolve(source,
	                    {src.desc.view_info.base_level, 1, src.desc.view_info.base_layer, 1},
	                    {dst.desc.view_info.base_level, 1, dst.desc.view_info.base_layer, 1});
	return true;
}

bool RenderExecutor::MatchThinTargets(const HW::Context& hw, uint32_t mrt_mask, const RenderState& rendering,
                                      uint32_t target_count, std::span<const uint32_t> target_images) {
	if (m_render_target_memo == nullptr || !m_render_target_memo->valid) {
		return false;
	}
	const auto& memo = *m_render_target_memo;
	if (memo.mrt_mask != mrt_mask) {
		return false;
	}
	const auto& targets = memo.draw_targets;
	const auto  count   = targets.color_count + (targets.depth.image_id ? 1u : 0u);
	if (target_count != count) {
		return false;
	}
	auto& cache = m_context.GetTextureCache();
	for (uint32_t i = 0; i < targets.color_count; i++) {
		const auto& target = targets.colors[i];
		const auto* img    = cache.m_slot_images.try_get(target.image_id);
		if (target_images[i] != target.image_id.index || img == nullptr || !img->registered ||
		    rendering.color_attachments[target.target_slot].image_view != memo.color_views[i]) {
			return false;
		}
	}
	if (targets.depth.image_id) {
		const auto  i   = targets.color_count;
		const auto* img = cache.m_slot_images.try_get(targets.depth.image_id);
		if (target_images[i] != targets.depth.image_id.index || img == nullptr || !img->registered ||
		    rendering.depth_stencil_attachment.image_view != memo.depth_view) {
			return false;
		}
	}
	return TryReuseRenderTargets(hw, mrt_mask);
}

bool RenderExecutor::PrepareThinTargets(CommandBuffer& buffer, uint32_t mrt_mask, bool ps_active,
                                          const RenderState& learned_rendering, uint32_t target_count,
                                          uint32_t color_count, std::span<const uint32_t> target_images,
                                          std::span<const uint64_t> target_serials,
                                          std::span<const uint32_t> bound_image_ids, RenderState& rendering_out,
                                          bool& targets_acquired) {
	const auto& hw = buffer.GetRegisters();
	if (MatchThinTargets(hw, mrt_mask, learned_rendering, target_count, target_images)) {
		m_render_targets_reused = true;
		rendering_out           = learned_rendering;
		targets_acquired        = false;
		return true;
	}
	ResolveDrawTargets(buffer, mrt_mask, false);
	const auto& targets       = *m_draw_targets;
	const auto  resolved_count = targets.color_count + (targets.depth.image_id ? 1u : 0u);
	if ((targets.color_count == 0 && !targets.depth.image_id && !ps_active) ||
	    targets.color_count != color_count || resolved_count != target_count) {
		ResetBindings();
		return false;
	}
	auto&      cache       = m_context.GetTextureCache();
	const auto valid_target = [&](ImageId id, uint32_t index, vk::ImageView learned_view) {
		const auto* img = cache.m_slot_images.try_get(id);
		return target_images[index] == id.index && img != nullptr && img->registered &&
		       img->serial == target_serials[index] && !img->depth_id && !img->binding.needs_rebind &&
		       !img->binding.is_bound && learned_view != nullptr &&
		       std::ranges::none_of(bound_image_ids, [&](uint32_t bound_id) { return bound_id == id.index; });
	};
	for (uint32_t i = 0; i < targets.color_count; i++) {
		const auto& target = targets.colors[i];
		if (!valid_target(target.image_id, i, learned_rendering.color_attachments[target.target_slot].image_view)) {
			ResetBindings();
			return false;
		}
	}
	if (targets.depth.image_id &&
	    !valid_target(targets.depth.image_id, targets.color_count,
	                  learned_rendering.depth_stencil_attachment.image_view)) {
		ResetBindings();
		return false;
	}
	CaptureRenderTargetKey(hw, mrt_mask);
	m_render_targets_reused             = false;
	vk::ImageAspectFlags feedback_aspects {};
	rendering_out = AcquireRenderTargets(buffer, m_draw_targets->colors, m_draw_targets->color_count,
	                                     m_draw_targets->depth, feedback_aspects, {});
	targets_acquired = true;
	return true;
}

void RenderExecutor::CommitThinTargets(const RenderState& rendering, uint32_t target_count,
                                       std::span<const vk::ImageLayout> target_layouts,
                                       std::span<const vk::AccessFlags2> target_access) {
	EXIT_IF(!m_render_targets_reused || m_render_target_memo == nullptr || !m_render_target_memo->valid);
	auto&       cache   = m_context.GetTextureCache();
	const auto& targets = m_render_target_memo->draw_targets;
	const auto  take    = [&](ImageId id, uint32_t i, vk::ImageLayout host_layout) {
		auto& image                          = cache.GetImage(id);
		image.binding.attachment_layout      = target_layouts[i];
		image.binding.attachment_host_layout = host_layout;
		image.binding.attachment_access      = target_access[i];
		image.write_count++;
		image.ContentChanged();
	};
	for (uint32_t i = 0; i < targets.color_count && i < target_count; i++) {
		const auto& target = targets.colors[i];
		take(target.image_id, i, rendering.color_attachments[target.target_slot].image_layout);
	}
	if (targets.depth.image_id && targets.color_count < target_count) {
		take(targets.depth.image_id, targets.color_count, rendering.depth_stencil_attachment.image_layout);
	}
}

bool RenderExecutor::CaptureThinTargets(const RenderState& rendering, uint32_t& target_count, uint32_t& color_count,
                                        std::span<uint32_t> target_images, std::span<uint64_t> target_serials,
                                        std::span<vk::ImageLayout> target_layouts,
                                        std::span<vk::AccessFlags2> target_access) {
	if (m_render_target_memo == nullptr || !m_render_target_memo->valid ||
	    m_render_target_memo->tick != m_context.GetCommandScheduler().CurrentTick()) {
		return false;
	}
	auto&       cache   = m_context.GetTextureCache();
	const auto& memo    = *m_render_target_memo;
	const auto& targets = *m_draw_targets;
	if (memo.image_set_epoch != cache.ImageSetEpoch() ||
	    memo.draw_targets.color_count != targets.color_count ||
	    memo.draw_targets.depth.image_id != targets.depth.image_id) {
		return false;
	}
	for (uint32_t i = 0; i < targets.color_count; i++) {
		const auto& target = targets.colors[i];
		if (memo.draw_targets.colors[i].image_id != target.image_id ||
		    rendering.color_attachments[target.target_slot].image_view != memo.color_views[i]) {
			return false;
		}
	}
	if (targets.depth.image_id && rendering.depth_stencil_attachment.image_view != memo.depth_view) {
		return false;
	}
	uint32_t   count = 0;
	const auto add   = [&](ImageId id) {
		const auto& image     = cache.GetImage(id);
		target_images[count]  = id.index;
		target_serials[count] = image.serial;
		target_layouts[count] = image.binding.attachment_layout;
		target_access[count]  = image.binding.attachment_access;
		count++;
	};
	for (uint32_t i = 0; i < targets.color_count; i++) {
		add(targets.colors[i].image_id);
	}
	if (targets.depth.image_id) {
		add(targets.depth.image_id);
	}
	target_count = count;
	color_count  = targets.color_count;
	return true;
}

#include "graphics/host_gpu/renderer/nativeXpr.inc"
#include "graphics/host_gpu/renderer/tableXpr.inc"

}
