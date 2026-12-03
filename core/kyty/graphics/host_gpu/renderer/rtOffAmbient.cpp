#include "graphics/host_gpu/renderer/rtOffAmbient.h"

#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "gpu_tiler_shaders/rt_off_ambient_depth_spv.h"
#include "gpu_tiler_shaders/rt_off_ambient_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/imageHeap.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineStoreTypes.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Libs::Graphics {

namespace {

constexpr float DefaultConstantLevel = 0.15f;

enum class Mode : uint8_t { Off, Constant };

struct SrtSlot {
	uint32_t sgpr   = UINT32_MAX;
	uint32_t offset = 0;

	[[nodiscard]] bool Valid() const noexcept { return sgpr != UINT32_MAX; }
	bool               operator==(const SrtSlot&) const = default;
};

struct ResolveTarget {
	SrtSlot light;
	SrtSlot light_float;
	SrtSlot depth;
	SrtSlot normal;
};

struct RadianceTarget {
	SrtSlot out;
};

struct AmbientConfig {
	Mode                                        mode  = Mode::Off;
	float                                       level = 0.0f;
	std::filesystem::path                       profile_path;
	std::unordered_map<uint64_t, ResolveTarget> resolves;
	std::unordered_map<uint64_t, RadianceTarget> radiances;
};

struct AmbientPush {
	uint32_t width  = 0;
	uint32_t height = 0;
	float    level  = 0.0f;
	uint32_t flags  = 0;
};

struct ResolvedImageIndices {
	std::vector<uint32_t> light;
	std::vector<uint32_t> depth;
	std::vector<uint32_t> depth_plan;
};

std::string_view Trim(std::string_view text) {
	while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) text.remove_prefix(1);
	while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) text.remove_suffix(1);
	return text;
}

std::string Lower(std::string_view text) {
	std::string out(text);
	for (char& ch: out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	return out;
}

bool ParseFloat(std::string_view text, float& out) {
	text = Trim(text);
	if (text.empty()) return false;
	std::string owned(text);
	char*       end = nullptr;
	const float val = std::strtof(owned.c_str(), &end);
	if (end != owned.c_str() + owned.size() || !std::isfinite(val)) return false;
	out = val;
	return true;
}

bool ParseHexU64(std::string_view text, uint64_t& out) {
	text = Trim(text);
	if (text.starts_with("0x") || text.starts_with("0X")) text.remove_prefix(2);
	if (text.empty() || text.size() > 16) return false;
	uint64_t   value = 0;
	const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
	if (ec != std::errc {} || end != text.data() + text.size() || value == 0) return false;
	out = value;
	return true;
}

bool ParseU32(std::string_view text, uint32_t& out) {
	text = Trim(text);
	if (text.empty()) return false;
	uint32_t   value = 0;
	const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
	if (ec != std::errc {} || end != text.data() + text.size()) return false;
	out = value;
	return true;
}

std::optional<SrtSlot> ParseSrtSlot(std::string_view text) {
	text = Trim(text);
	if (text.size() < 2 || (text[0] != 's' && text[0] != 'S')) return std::nullopt;
	text.remove_prefix(1);
	const auto plus = text.find('+');
	uint32_t   sgpr = 0;
	uint32_t   off  = 0;
	if (plus == std::string_view::npos) {
		if (!ParseU32(text, sgpr)) return std::nullopt;
	} else {
		if (!ParseU32(text.substr(0, plus), sgpr) || !ParseU32(text.substr(plus + 1), off)) return std::nullopt;
	}
	return SrtSlot {sgpr, off};
}

bool ParseLevelSpec(std::string_view text, Mode& mode, float& level) {
	const std::string lower = Lower(Trim(text));
	if (lower.empty()) return false;
	if (lower == "0" || lower == "off" || lower == "false" || lower == "none") {
		mode  = Mode::Off;
		level = 0.0f;
		return true;
	}
	std::string_view number = lower;
	if (number.starts_with("constant:")) {
		number.remove_prefix(9);
	}
	float parsed = 0.0f;
	if (!ParseFloat(number, parsed) || parsed <= 0.0f) return false;
	mode  = Mode::Constant;
	level = parsed;
	return true;
}

std::filesystem::path FindProfilePath(bool& explicit_path) {
	if (const char* env = std::getenv("KYTY_AMBIENT_PROFILE"); env != nullptr && *env != '\0') {
		explicit_path = true;
		return std::filesystem::path(env);
	}
	explicit_path = false;
	const std::string           title_id = PipelineCacheTitleId();
	const std::filesystem::path cache    = PipelineCacheDirectory();
	std::vector<std::filesystem::path> candidates;
	if (!title_id.empty()) {
		const std::string named = "anyps5-ambient." + title_id + ".ini";
		candidates.emplace_back(named);
		candidates.push_back(cache / named);
	}
	candidates.emplace_back("anyps5-ambient.ini");
	candidates.push_back(cache / "anyps5-ambient.ini");
	std::error_code ec;
	for (const auto& candidate: candidates) {
		if (std::filesystem::is_regular_file(candidate, ec) && !ec) return candidate;
	}
	return {};
}

bool LoadProfileFile(const std::filesystem::path& path, AmbientConfig& config, std::string& default_spec) {
	std::ifstream file(path);
	if (!file.is_open()) return false;
	SrtSlot default_light {};
	SrtSlot default_light_float {};
	SrtSlot default_depth {};
	SrtSlot default_normal {};
	SrtSlot default_radiance_out {};
	struct RawResolve {
		uint64_t hash = 0;
		SrtSlot  light;
		SrtSlot  light_float;
	};
	struct RawRadiance {
		uint64_t hash = 0;
		SrtSlot  out;
	};
	std::vector<RawResolve>  raw_resolves;
	std::vector<RawRadiance> raw_radiances;
	std::string              line;
	size_t                   line_no = 0;
	while (std::getline(file, line)) {
		++line_no;
		if (line_no == 1 && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
		const auto comment = line.find_first_of("#;");
		const auto content = Trim(std::string_view(line).substr(0, comment));
		if (content.empty()) continue;
		const auto eq = content.find('=');
		if (eq == std::string_view::npos) continue;
		const std::string key   = Lower(Trim(content.substr(0, eq)));
		const auto        value = Trim(content.substr(eq + 1));
		if (key == "default") {
			default_spec = std::string(value);
		} else if (key == "light") {
			if (const auto slot = ParseSrtSlot(value)) default_light = *slot;
		} else if (key == "light_float") {
			if (const auto slot = ParseSrtSlot(value)) default_light_float = *slot;
		} else if (key == "depth") {
			if (const auto slot = ParseSrtSlot(value)) default_depth = *slot;
		} else if (key == "normal") {
			if (const auto slot = ParseSrtSlot(value)) default_normal = *slot;
		} else if (key == "radiance_out") {
			if (const auto slot = ParseSrtSlot(value)) default_radiance_out = *slot;
		} else if (key == "resolve") {
			size_t pos = 0;
			while (pos <= value.size()) {
				const auto comma = value.find(',', pos);
				const auto token = Trim(comma == std::string_view::npos ? value.substr(pos)
				                                                        : value.substr(pos, comma - pos));
				if (!token.empty()) {
					const auto at       = token.find('@');
					const auto hash_str = at == std::string_view::npos ? token : token.substr(0, at);
					uint64_t   hash     = 0;
					if (ParseHexU64(hash_str, hash)) {
						RawResolve entry {.hash = hash};
						if (at != std::string_view::npos) {
							const auto slots = token.substr(at + 1);
							const auto colon = slots.find(':');
							if (colon == std::string_view::npos) {
								if (const auto s = ParseSrtSlot(slots)) entry.light = *s;
							} else {
								if (const auto s0 = ParseSrtSlot(slots.substr(0, colon))) entry.light = *s0;
								if (const auto s1 = ParseSrtSlot(slots.substr(colon + 1))) entry.light_float = *s1;
							}
						}
						raw_resolves.push_back(entry);
					}
				}
				if (comma == std::string_view::npos) break;
				pos = comma + 1;
			}
		} else if (key == "radiance") {
			size_t pos = 0;
			while (pos <= value.size()) {
				const auto comma = value.find(',', pos);
				const auto token = Trim(comma == std::string_view::npos ? value.substr(pos)
				                                                        : value.substr(pos, comma - pos));
				if (!token.empty()) {
					const auto at       = token.find('@');
					const auto hash_str = at == std::string_view::npos ? token : token.substr(0, at);
					uint64_t   hash     = 0;
					if (ParseHexU64(hash_str, hash)) {
						RawRadiance entry {.hash = hash};
						if (at != std::string_view::npos) {
							if (const auto s = ParseSrtSlot(token.substr(at + 1))) entry.out = *s;
						}
						raw_radiances.push_back(entry);
					}
				}
				if (comma == std::string_view::npos) break;
				pos = comma + 1;
			}
		}
	}
	for (const auto& entry: raw_resolves) {
		ResolveTarget target {};
		target.light       = entry.light.Valid() ? entry.light : default_light;
		target.light_float = entry.light_float.Valid() ? entry.light_float : default_light_float;
		target.depth       = default_depth;
		target.normal      = default_normal;
		if (target.light.Valid()) {
			config.resolves[entry.hash] = target;
		}
	}
	for (const auto& entry: raw_radiances) {
		RadianceTarget target {};
		target.out = entry.out.Valid() ? entry.out : default_radiance_out;
		if (target.out.Valid()) {
			config.radiances[entry.hash] = target;
		}
	}
	config.profile_path = path;
	return !config.resolves.empty();
}

const AmbientConfig& GetConfig() {
	static const AmbientConfig config = [] {
		AmbientConfig out {};
		if (Config::NativeRtEnabled() || Config::RayTracingEmulation()) {
			return out;
		}
		const char* env_level     = std::getenv("KYTY_AMBIENT");
		bool        explicit_path = false;
		const auto  profile_path  = FindProfilePath(explicit_path);
		if (profile_path.empty()) {
			if (env_level != nullptr && *env_level != '\0') {
				Mode  requested = Mode::Off;
				float val       = 0.0f;
				if (ParseLevelSpec(env_level, requested, val) && requested != Mode::Off) {
					Log::WriteToConsoleAndLog(
					    "[kyty] RT-off ambient requested but no ambient profile was found\n");
				}
			}
			return out;
		}
		std::string default_spec;
		if (!LoadProfileFile(profile_path, out, default_spec)) {
			if (explicit_path) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "[kyty] RT-off ambient profile unreadable or empty: {}\n", profile_path.string()));
			}
			return out;
		}
		if (env_level != nullptr && *env_level != '\0') {
			if (!ParseLevelSpec(env_level, out.mode, out.level)) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "[kyty] ignoring invalid KYTY_AMBIENT={}\n", env_level));
				out.mode  = Mode::Off;
				out.level = 0.0f;
				return out;
			}
		} else if (!default_spec.empty()) {
			if (!ParseLevelSpec(default_spec, out.mode, out.level)) {
				out.mode  = Mode::Constant;
				out.level = DefaultConstantLevel;
			}
		} else {
			out.mode  = Mode::Constant;
			out.level = DefaultConstantLevel;
		}
		if (out.mode != Mode::Off) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty] RT-off ambient enabled: mode=constant level={:.4f} resolve_programs={} profile={}\n",
			    out.level, out.resolves.size(), out.profile_path.string()));
		}
		return out;
	}();
	return config;
}

std::optional<SrtSlot> ExtractImageSlot(const ShaderRecompiler::IR::ResourcePlan& plan, uint32_t source_index) {
	if (source_index >= plan.descriptor_sources.size()) return std::nullopt;
	const auto& source = plan.descriptor_sources[source_index];
	if (source.dword_count < 4u || source.indirect_descriptor.has_value()) return std::nullopt;
	auto value = source.dwords[0].Resolve();
	for (uint32_t step = 0; step < 8u; ++step) {
		const auto* inst = value.TryInstruction();
		if (inst == nullptr) return std::nullopt;
		if (inst->GetOpcode() == ShaderRecompiler::IR::ValueOpcode::Phi) {
			const auto invariant = ShaderRecompiler::IR::ResolveInvariantPhi(plan, value);
			if (invariant.IsEmpty() || invariant == value) {
				if (inst->NumArgs() == 0) return std::nullopt;
				value = inst->Arg(0).Resolve();
			} else {
				value = invariant.Resolve();
			}
			continue;
		}
		if (inst->GetOpcode() == ShaderRecompiler::IR::ValueOpcode::ReadConst) {
			const auto slot = inst->Arg(1).Resolve();
			if (!slot.IsImmediate() || slot.GetType() != ShaderRecompiler::IR::Type::U32 ||
			    slot.U32() >= plan.srt_reads.size()) {
				return std::nullopt;
			}
			value = plan.srt_reads[slot.U32()].value.Resolve();
			continue;
		}
		break;
	}
	const auto* load = value.TryInstruction();
	if (load == nullptr || load->GetOpcode() != ShaderRecompiler::IR::ValueOpcode::LoadAddressU32 ||
	    load->NumArgs() != 4u) {
		return std::nullopt;
	}
	const auto mem_idx = load->Flags<ShaderRecompiler::IR::MemoryFlags>().index;
	if (mem_idx >= plan.memory_info.size()) return std::nullopt;
	const auto& memory = plan.memory_info[mem_idx];
	const auto* handle = load->Arg(0).Resolve().TryInstruction();
	if (handle == nullptr || handle->GetOpcode() != ShaderRecompiler::IR::ValueOpcode::GetAddressResource ||
	    handle->NumArgs() != 2u) {
		return std::nullopt;
	}
	const auto* lo = handle->Arg(0).Resolve().TryInstruction();
	if (lo == nullptr || lo->GetOpcode() != ShaderRecompiler::IR::ValueOpcode::GetUserData ||
	    lo->Arg(0).GetType() != ShaderRecompiler::IR::Type::ScalarReg) {
		return std::nullopt;
	}
	uint32_t   extra = 0u;
	const auto arg1  = load->Arg(1).Resolve();
	if (arg1.IsImmediate() && arg1.GetType() == ShaderRecompiler::IR::Type::U32) {
		extra = arg1.U32() & ~3u;
	} else if (!arg1.IsEmpty()) {
		return std::nullopt;
	}
	const uint32_t sgpr   = static_cast<uint32_t>(ShaderRecompiler::IR::RegIndex(lo->Arg(0).ScalarRegister()));
	const uint32_t offset = (static_cast<uint32_t>(memory.offset) & ~3u) + extra;
	return SrtSlot {sgpr, offset};
}

bool IsReadableDepthLayout(vk::ImageLayout layout) noexcept {
	switch (layout) {
		case vk::ImageLayout::eShaderReadOnlyOptimal:
		case vk::ImageLayout::eGeneral:
		case vk::ImageLayout::eDepthStencilReadOnlyOptimal:
		case vk::ImageLayout::eDepthReadOnlyOptimal:
		case vk::ImageLayout::eReadOnlyOptimal: return true;
		default: return false;
	}
}

bool IsFloatDepthViewFormat(vk::Format format) noexcept {
	switch (format) {
		case vk::Format::eD32Sfloat:
		case vk::Format::eD32SfloatS8Uint:
		case vk::Format::eD16Unorm:
		case vk::Format::eD24UnormS8Uint:
		case vk::Format::eR32Sfloat:
		case vk::Format::eR16Unorm:
		case vk::Format::eR16Sfloat: return true;
		default: return false;
	}
}

}

struct RtOffAmbient::Impl {
	explicit Impl(RenderContext& context): context(context), device(context.GetGraphics().device) {
		CreatePipeline(false, plain_set_layout, plain_layout, plain_pipeline, RT_OFF_AMBIENT_SPV,
		               "rt-off ambient plain");
		CreatePipeline(true, depth_set_layout, depth_layout, depth_pipeline, RT_OFF_AMBIENT_DEPTH_SPV,
		               "rt-off ambient depth");
	}

	~Impl() {
		DestroyPipeline(plain_set_layout, plain_layout, plain_pipeline);
		DestroyPipeline(depth_set_layout, depth_layout, depth_pipeline);
	}

	void CreatePipeline(bool with_depth, vk::DescriptorSetLayout& set_layout, vk::PipelineLayout& pipe_layout,
	                    vk::Pipeline& pipe, std::span<const uint32_t> code, const char* label) {
		std::array<vk::DescriptorSetLayoutBinding, 2> bindings {{
		    {0, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
		    {1, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
		}};
		vk::DescriptorSetLayoutCreateInfo set_info {};
		set_info.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
		set_info.bindingCount = with_depth ? 2u : 1u;
		set_info.pBindings    = bindings.data();
		RequireVulkanSuccess(device.createDescriptorSetLayout(&set_info, nullptr, &set_layout),
		                     "create rt-off ambient descriptor layout");
		const vk::PushConstantRange push {vk::ShaderStageFlagBits::eCompute, 0, sizeof(AmbientPush)};
		vk::PipelineLayoutCreateInfo layout_info {};
		layout_info.setLayoutCount         = 1;
		layout_info.pSetLayouts            = &set_layout;
		layout_info.pushConstantRangeCount = 1;
		layout_info.pPushConstantRanges    = &push;
		RequireVulkanSuccess(device.createPipelineLayout(&layout_info, nullptr, &pipe_layout),
		                     "create rt-off ambient pipeline layout");
		pipe = CreateComputePipeline(device, code, pipe_layout, label);
		SetVulkanObjectNameF(device, pipe, "{}", label);
	}

	void DestroyPipeline(vk::DescriptorSetLayout& set_layout, vk::PipelineLayout& pipe_layout, vk::Pipeline& pipe) {
		if (pipe) {
			MemoryTelemetry::Destroy(device, pipe);
			pipe = nullptr;
		}
		if (pipe_layout) {
			device.destroyPipelineLayout(pipe_layout, nullptr);
			pipe_layout = nullptr;
		}
		if (set_layout) {
			device.destroyDescriptorSetLayout(set_layout, nullptr);
			set_layout = nullptr;
		}
	}

	const ResolvedImageIndices& LookupSlots(const ShaderModule& module, const ResolveTarget& target) {
		if (const auto found = module_slots.find(&module); found != module_slots.end()) {
			return found->second;
		}
		ResolvedImageIndices resolved {};
		if (module.plan != nullptr) {
			const auto& images = module.info.info.images;
			for (uint32_t i = 0; i < images.size(); ++i) {
				const auto slot = ExtractImageSlot(*module.plan, images[i].source);
				if (!slot) continue;
				if (images[i].written && *slot == target.light) {
					resolved.light.push_back(i);
				} else if (!images[i].written && target.depth.Valid() && *slot == target.depth) {
					resolved.depth.push_back(i);
				}
			}
			if (target.depth.Valid()) {
				const auto& plan_images = module.plan->info.images;
				for (uint32_t i = 0; i < plan_images.size(); ++i) {
					if (plan_images[i].written) continue;
					const auto slot = ExtractImageSlot(*module.plan, plan_images[i].source);
					if (slot && *slot == target.depth) {
						resolved.depth_plan.push_back(i);
					}
				}
			}
		}
		return module_slots.emplace(&module, std::move(resolved)).first->second;
	}

	RenderContext&                                                  context;
	vk::Device                                                      device;
	vk::DescriptorSetLayout                                         plain_set_layout = nullptr;
	vk::PipelineLayout                                              plain_layout     = nullptr;
	vk::Pipeline                                                    plain_pipeline   = nullptr;
	vk::DescriptorSetLayout                                         depth_set_layout = nullptr;
	vk::PipelineLayout                                              depth_layout     = nullptr;
	vk::Pipeline                                                    depth_pipeline   = nullptr;
	std::unordered_map<const ShaderModule*, ResolvedImageIndices>   module_slots;
	std::unordered_set<uint64_t>                                    logged_active;
	std::unordered_set<uint64_t>                                    logged_skipped;
};

RtOffAmbient::RtOffAmbient(RenderContext& context): m_impl(std::make_unique<Impl>(context)) {}

RtOffAmbient::~RtOffAmbient() = default;

bool RtOffAmbient::Active() {
	return GetConfig().mode != Mode::Off;
}

bool RtOffAmbient::TracksProgram(uint64_t shader_hash) {
	const auto& config = GetConfig();
	if (config.mode == Mode::Off) return false;
	return config.resolves.contains(shader_hash) || config.radiances.contains(shader_hash);
}

void RtOffAmbient::AfterDispatch(CommandRecorder vk_buffer, const ShaderModule& module,
                                 const PreparedBindings& bindings) {
	const auto& config = GetConfig();
	if (config.mode == Mode::Off) return;
	const uint64_t hash     = module.info.shader_hash;
	const auto     resolved = config.resolves.find(hash);
	if (resolved == config.resolves.end()) return;

	const auto& indices = m_impl->LookupSlots(module, resolved->second);
	if (indices.light.empty()) {
		if (m_impl->logged_skipped.insert(hash).second) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty] RT-off ambient skipped shader={:016x}: light slot s{}+{} not found in module\n",
			    hash, resolved->second.light.sgpr, resolved->second.light.offset));
		}
		return;
	}
	const TextureBinding* light_ptr = nullptr;
	for (const uint32_t idx: indices.light) {
		if (idx >= bindings.images.size()) continue;
		const auto& candidate = bindings.images[idx];
		if (!candidate.image_id || candidate.image_view == nullptr) continue;
		light_ptr = &candidate;
		if (candidate.layout == vk::ImageLayout::eGeneral) break;
	}
	if (light_ptr == nullptr) {
		if (m_impl->logged_skipped.insert(hash).second) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty] RT-off ambient skipped shader={:016x}: light slot s{}+{} unbound across {} arms\n",
			    hash, resolved->second.light.sgpr, resolved->second.light.offset, indices.light.size()));
		}
		return;
	}
	const auto& light_binding = *light_ptr;
	if (light_binding.layout != vk::ImageLayout::eGeneral ||
	    light_binding.desc.view_info.type != vk::ImageViewType::e2D) {
		if (m_impl->logged_skipped.insert(hash).second) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty] RT-off ambient skipped shader={:016x}: light layout={} view_type={}\n",
			    hash, vk::to_string(light_binding.layout), vk::to_string(light_binding.desc.view_info.type)));
		}
		return;
	}
	auto& texture_cache = m_impl->context.GetTextureCache();
	auto& light_image   = texture_cache.GetImage(light_binding.image_id);
	if (light_image.info.samples != 1) {
		if (m_impl->logged_skipped.insert(hash).second) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty] RT-off ambient skipped shader={:016x}: light samples={}\n",
			    hash, light_image.info.samples));
		}
		return;
	}
	const auto extent = light_image.info.MipExtent(light_binding.desc.view_info.base_level);
	if (extent.width == 0 || extent.height == 0 || extent.depth != 1) {
		if (m_impl->logged_skipped.insert(hash).second) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty] RT-off ambient skipped shader={:016x}: light extent={}x{}x{}\n",
			    hash, extent.width, extent.height, extent.depth));
		}
		return;
	}

	vk::ImageView light_view = light_binding.image_view;
	if (light_binding.desc.view_info.format != vk::Format::eR32Uint) {
		if (ImageViewOps::FormatsCompatible(light_image.info.pixel_format, vk::Format::eR32Uint)) {
			auto view_info   = light_binding.desc.view_info;
			view_info.format = vk::Format::eR32Uint;
			light_view       = texture_cache.FindImageView(light_binding.image_id, view_info);
		} else {
			if (m_impl->logged_skipped.insert(hash).second) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "[kyty] RT-off ambient skipped shader={:016x}: unsupported light format {}\n",
				    hash, vk::to_string(light_binding.desc.view_info.format)));
			}
			return;
		}
	}
	if (light_view == nullptr) return;

	vk::ImageView   depth_view   = nullptr;
	vk::ImageLayout depth_layout = vk::ImageLayout::eUndefined;
	for (const uint32_t idx: indices.depth) {
		if (idx >= bindings.images.size()) continue;
		const auto& depth_binding = bindings.images[idx];
		if (depth_binding.image_id && depth_binding.image_view != nullptr &&
		    depth_binding.desc.view_info.type == vk::ImageViewType::e2D &&
		    IsReadableDepthLayout(depth_binding.layout) &&
		    IsFloatDepthViewFormat(depth_binding.desc.view_info.format)) {
			auto&      depth_image = texture_cache.GetImage(depth_binding.image_id);
			const auto dext        = depth_image.info.MipExtent(depth_binding.desc.view_info.base_level);
			if (depth_image.info.samples == 1 && dext.width == extent.width && dext.height == extent.height) {
				depth_view   = depth_binding.image_view;
				depth_layout = depth_binding.layout;
				break;
			}
		}
	}
	if (depth_view == nullptr && module.plan != nullptr) {
		const auto& heap = m_impl->context.GetImageHeap();
		for (const uint32_t plan_idx: indices.depth_plan) {
			const auto bound = heap.FindActiveListImage(module.plan, plan_idx);
			if (!bound.image || bound.view == nullptr || bound.view_type != vk::ImageViewType::e2D ||
			    !IsReadableDepthLayout(bound.layout) || !IsFloatDepthViewFormat(bound.format)) {
				continue;
			}
			auto&      depth_image = texture_cache.GetImage(bound.image);
			const auto dext        = depth_image.info.MipExtent(bound.base_level);
			if (depth_image.info.samples == 1 && dext.width == extent.width && dext.height == extent.height) {
				depth_view   = bound.view;
				depth_layout = bound.layout;
				break;
			}
		}
	}

	if (m_impl->logged_active.insert(hash).second) {
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty] RT-off ambient running: shader={:016x} extent={}x{} light_fmt={} depth={} level={:.4f}\n",
		    hash, extent.width, extent.height, vk::to_string(light_binding.desc.view_info.format),
		    depth_view != nullptr ? "yes" : "no", config.level));
	}

	const bool               use_depth = depth_view != nullptr;
	const vk::Pipeline       pipeline  = use_depth ? m_impl->depth_pipeline : m_impl->plain_pipeline;
	const vk::PipelineLayout layout    = use_depth ? m_impl->depth_layout : m_impl->plain_layout;
	const vk::DescriptorImageInfo light_info {nullptr, light_view, vk::ImageLayout::eGeneral};
	const vk::DescriptorImageInfo depth_info {nullptr, depth_view, depth_layout};
	std::array<vk::WriteDescriptorSet, 2> writes {};
	writes[0].dstBinding      = 0;
	writes[0].descriptorCount = 1;
	writes[0].descriptorType  = vk::DescriptorType::eStorageImage;
	writes[0].pImageInfo      = &light_info;
	writes[1].dstBinding      = 1;
	writes[1].descriptorCount = 1;
	writes[1].descriptorType  = vk::DescriptorType::eSampledImage;
	writes[1].pImageInfo      = &depth_info;

	const AmbientPush push {extent.width, extent.height, config.level, 0u};

	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	before.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
	vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
	                          vk::PipelineStageFlagBits::eComputeShader, {}, 1, &before, 0, nullptr, 0, nullptr);
	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
	vk_buffer.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, use_depth ? 2u : 1u, writes.data());
	vk_buffer.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
	vk_buffer.dispatch((extent.width + 7u) / 8u, (extent.height + 7u) / 8u, 1u);
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	after.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                      vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite;
	vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
	                          vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eAllGraphics |
	                              vk::PipelineStageFlagBits::eTransfer,
	                          {}, 1, &after, 0, nullptr, 0, nullptr);
}

void RunRtOffAmbient(std::unique_ptr<RtOffAmbient, void (*)(RtOffAmbient*)>& pass, RenderContext& context,
                     CommandRecorder vk_buffer, const ShaderModule& module, const PreparedBindings& bindings) {
	if (!RtOffAmbient::Active()) return;
	if (!RtOffAmbient::TracksProgram(module.info.shader_hash)) return;
	if (!pass) {
		pass = {new RtOffAmbient(context), [](RtOffAmbient* instance) { delete instance; }};
	}
	pass->AfterDispatch(vk_buffer, module, bindings);
}

}
