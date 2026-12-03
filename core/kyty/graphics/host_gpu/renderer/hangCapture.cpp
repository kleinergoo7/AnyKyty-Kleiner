#include "graphics/host_gpu/renderer/hangCapture.h"

#include "common/assert.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/imageHeap.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineStoreTypes.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/stallSnapshot.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Libs::Graphics::HangCapture {

namespace {

constexpr uint64_t BufferLimit     = 16ull << 20u;
constexpr uint64_t ImageLimit      = 128ull << 20u;
constexpr uint64_t TableBytes      = 16ull << 10u;
constexpr uint64_t DefaultBudget   = 3072ull << 20u;
constexpr uint32_t DrawsPerFrame   = 16;
constexpr uint32_t RecentDraws     = 48;
constexpr uint32_t MarkerBytes     = 16;
constexpr uint32_t MarkerBase      = 0x48430000u;

struct Config {
	Plan                  plan;
	uint64_t              budget = DefaultBudget;
	std::filesystem::path directory;
};

bool ParseNumber(std::string_view text, uint32_t& out) {
	const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out, 10);
	return !text.empty() && error == std::errc {} && end == text.data() + text.size();
}

struct Pending {
	VkBuffer       buffer     = VK_NULL_HANDLE;
	VmaAllocation  allocation = VK_NULL_HANDLE;
	const uint8_t* data       = nullptr;
	uint64_t       bytes      = 0;
	uint64_t       marker_at  = 0;
	uint32_t       marker     = 0;
	uint64_t       tick       = 0;
	std::string    name;
	std::string    meta;
};

struct Writer {
	uint64_t hash = 0;
	uint64_t op   = 0;
	uint64_t tick = 0;
	uint32_t flip = 0;
	bool     draw = false;
};

std::mutex                             g_mutex;
std::vector<Pending>                   g_pending;
std::unordered_map<uint64_t, Writer>   g_writers;
std::unordered_map<uint64_t, uint32_t> g_frame_draws;
std::deque<std::string>                g_recent;
uint64_t                               g_spent    = 0;
uint64_t                               g_op       = 0;
uint64_t                               g_sequence = 0;
uint32_t                               g_flip     = 0;
uint32_t                               g_first    = UINT32_MAX;
uint32_t                               g_markers  = 0;
bool                                   g_budget_logged = false;

void Section(void* owner, std::FILE* file);

const Config& Settings() {
	static const Config config = [] {
		Config      result;
		const char* value = std::getenv("KYTY_HANG_CAPTURE");
		if (value == nullptr || *value == '\0') return result;
		auto plan = Parse(value);
		if (!plan) {
			EXIT("KYTY_HANG_CAPTURE must be <pixel shader hash>[,<pixel shader hash>...][@<every>x<frames>], not %s\n", value);
		}
		result.plan = std::move(*plan);
		if (!StallSnapshot::Enabled()) {
			EXIT("KYTY_HANG_CAPTURE needs KYTY_HANG_SNAPSHOT_DIR for its files\n");
		}
		result.directory = std::filesystem::path(StallSnapshot::Directory()) / "capture";
		std::error_code error;
		std::filesystem::create_directories(result.directory, error);
		if (const char* budget = std::getenv("KYTY_HANG_CAPTURE_MIB"); budget != nullptr && *budget != '\0') {
			uint32_t mib = 0;
			if (!ParseNumber(budget, mib) || mib == 0) EXIT("KYTY_HANG_CAPTURE_MIB must be a positive size, not %s\n", budget);
			result.budget = uint64_t {mib} << 20u;
		}
		std::string programs;
		for (const auto hash: result.plan.programs) programs += fmt::format("{}{:016x}", programs.empty() ? "" : " ", hash);
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-hang-capture] pixel shaders {}: every draw is described in {}/capture.jsonl with the last writer of each "
		    "image it reads; from the first frame that draws one of them, one frame in {} ({} frames) also copies the inputs "
		    "of their draws before the draw, never drawing them twice ({} MiB in all); a hang snapshot writes the copies "
		    "still in flight\n",
		    programs, result.directory.string(), result.plan.every, result.plan.frames, result.budget >> 20u));
		StallSnapshot::Register(&g_mutex, "hang capture", &Section);
		return result;
	}();
	return config;
}

uint32_t TexelBytes(vk::Format format) {
	switch (format) {
		case vk::Format::eR8Unorm:
		case vk::Format::eR8Uint: return 1;
		case vk::Format::eR16Sfloat:
		case vk::Format::eR16Uint:
		case vk::Format::eR16Unorm:
		case vk::Format::eR8G8Unorm: return 2;
		case vk::Format::eR32Uint:
		case vk::Format::eR32Sint:
		case vk::Format::eR32Sfloat:
		case vk::Format::eE5B9G9R9UfloatPack32:
		case vk::Format::eB10G11R11UfloatPack32:
		case vk::Format::eR8G8B8A8Unorm:
		case vk::Format::eR8G8B8A8Uint:
		case vk::Format::eR8G8B8A8Srgb:
		case vk::Format::eB8G8R8A8Unorm:
		case vk::Format::eA2B10G10R10UnormPack32:
		case vk::Format::eA2R10G10B10UnormPack32:
		case vk::Format::eR16G16Sfloat:
		case vk::Format::eR16G16Unorm:
		case vk::Format::eR16G16Uint: return 4;
		case vk::Format::eR16G16B16A16Sfloat:
		case vk::Format::eR16G16B16A16Unorm:
		case vk::Format::eR16G16B16A16Uint:
		case vk::Format::eR32G32Sfloat:
		case vk::Format::eR32G32Uint: return 8;
		case vk::Format::eR32G32B32A32Sfloat:
		case vk::Format::eR32G32B32A32Uint: return 16;
		default: return 0;
	}
}

void WriteIndex(const std::string& line) {
	std::ofstream index(Settings().directory / "capture.jsonl", std::ios::app);
	index << line << '\n';
}

bool MarkerSeen(const Pending& pending) {
	uint32_t words[MarkerBytes / 4] {};
	std::memcpy(words, pending.data + pending.marker_at, sizeof(words));
	return std::all_of(std::begin(words), std::end(words), [&](uint32_t word) { return word == pending.marker; });
}

void Store(GraphicContext& graphics, const Pending& pending, bool settled) {
	const bool readable = vmaInvalidateAllocation(graphics.allocator, pending.allocation, 0, VK_WHOLE_SIZE) == VK_SUCCESS;
	const bool complete = readable && MarkerSeen(pending);
	if (readable) {
		std::ofstream file(Settings().directory / pending.name, std::ios::binary | std::ios::trunc);
		file.write(reinterpret_cast<const char*>(pending.data), static_cast<std::streamsize>(pending.bytes));
	}
	WriteIndex(fmt::format("{{\"kind\":\"file\",\"file\":\"{}\",\"bytes\":{},\"complete\":{},\"settled\":{}{}}}", pending.name,
	                       pending.bytes, complete ? "true" : "false", settled ? "true" : "false", pending.meta));
}

void Poll(RenderContext& context) {
	auto& scheduler = context.GetCommandScheduler();
	for (auto it = g_pending.begin(); it != g_pending.end();) {
		if (!scheduler.IsFree(it->tick)) {
			++it;
			continue;
		}
		Store(context.GetGraphics(), *it, true);
		vmaDestroyBuffer(context.GetGraphics().allocator, it->buffer, it->allocation);
		it = g_pending.erase(it);
	}
}

GraphicContext* g_graphics = nullptr;

void Section(void*, std::FILE* file) {
	std::unique_lock lock(g_mutex, std::try_to_lock);
	if (!lock.owns_lock()) {
		std::fprintf(file, "the capture lock is held by a recording thread; copies in flight are not written\n");
		return;
	}
	std::fprintf(file, "%zu copies in flight written to %s (settled false), the last listed draws:\n", g_pending.size(),
	             Settings().directory.string().c_str());
	if (g_graphics != nullptr) {
		for (const auto& pending: g_pending) Store(*g_graphics, pending, false);
	}
	for (const auto& line: g_recent) std::fprintf(file, "%s\n", line.c_str());
}

bool HostBuffer(RenderContext& context, uint64_t bytes, Pending& pending) {
	const auto& config = Settings();
	if (bytes == 0) return false;
	if (g_spent + bytes > config.budget) {
		if (!g_budget_logged) {
			g_budget_logged = true;
			Log::WriteToConsoleAndLog(fmt::format("[kyty-hang-capture] the {} MiB budget is spent at flip {}\n", config.budget >> 20u,
			                                      g_flip));
		}
		return false;
	}
	auto&              graphics  = context.GetGraphics();
	const uint64_t     marker_at = (bytes + 3u) & ~uint64_t {3};
	VkBufferCreateInfo create {};
	create.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	create.size  = marker_at + MarkerBytes;
	create.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo allocation_info {};
	allocation_info.usage = VMA_MEMORY_USAGE_AUTO;
	allocation_info.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
	VmaAllocationInfo info {};
	if (vmaCreateBuffer(graphics.allocator, &create, &allocation_info, &pending.buffer, &pending.allocation, &info) != VK_SUCCESS) {
		return false;
	}
	pending.data = static_cast<const uint8_t*>(info.pMappedData);
	if (pending.data == nullptr) {
		vmaDestroyBuffer(graphics.allocator, pending.buffer, pending.allocation);
		return false;
	}
	std::memset(const_cast<uint8_t*>(pending.data) + marker_at, 0, MarkerBytes);
	(void)vmaFlushAllocation(graphics.allocator, pending.allocation, 0, VK_WHOLE_SIZE);
	pending.bytes     = bytes;
	pending.marker_at = marker_at;
	pending.marker    = MarkerBase | (++g_markers & 0xffffu);
	g_spent += bytes;
	g_graphics = &graphics;
	return true;
}

void Finish(RenderContext& context, CommandRecorder recorder, Pending&& pending, std::string name, std::string meta) {
	vk::MemoryBarrier copied {};
	copied.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	copied.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
	recorder.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer, {}, 1, &copied, 0, nullptr,
	                         0, nullptr);
	recorder.fillBuffer(vk::Buffer(pending.buffer), pending.marker_at, MarkerBytes, pending.marker);
	vk::MemoryBarrier host {};
	host.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	host.dstAccessMask = vk::AccessFlagBits::eHostRead;
	recorder.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, 1, &host, 0, nullptr, 0,
	                         nullptr);
	pending.tick = context.GetCommandScheduler().CurrentTick();
	pending.name = std::move(name);
	pending.meta = std::move(meta);
	g_pending.push_back(std::move(pending));
}

std::string CopyBuffer(RenderContext& context, CommandBuffer& buffer, vk::Buffer source, uint64_t offset, uint64_t range,
                       const std::string& name, const std::string& meta) {
	if (!source) return "none";
	if (range == VK_WHOLE_SIZE) return "whole";
	const uint64_t bytes = std::min(range, BufferLimit);
	Pending        pending;
	if (!HostBuffer(context, bytes, pending)) return "budget";
	buffer.EndRendering();
	const auto        recorder = buffer.Handle();
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask = vk::AccessFlagBits::eTransferRead;
	recorder.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, 1, &before, 0,
	                         nullptr, 0, nullptr);
	const vk::BufferCopy region {offset, 0, bytes};
	recorder.copyBuffer(source, vk::Buffer(pending.buffer), 1, &region);
	Finish(context, recorder, std::move(pending), name,
	       fmt::format(",\"offset\":{},\"range\":{}{}", offset, range, meta));
	return name;
}

std::string CopyImage(RenderContext& context, CommandBuffer& buffer, Image& image, uint32_t level, const std::string& name,
                      const std::string& meta) {
	if (image.info.samples != 1) return "multisampled";
	if (!image.backing.subresource_states.empty()) return "subresources";
	const uint32_t texel = TexelBytes(image.backing.format);
	if (texel == 0) return fmt::format("format {}", vk::to_string(image.backing.format));
	const auto     mip   = image.info.MipExtent(level);
	const uint64_t bytes = uint64_t {mip.width} * mip.height * std::max(mip.depth, 1u) * texel;
	if (bytes > ImageLimit) return "size";
	Pending pending;
	if (!HostBuffer(context, bytes, pending)) return "budget";
	buffer.EndRendering();
	vk::BufferImageCopy region {};
	region.imageSubresource = {vk::ImageAspectFlagBits::eColor, level, 0, 1};
	region.imageExtent      = vk::Extent3D {mip.width, mip.height, std::max(mip.depth, 1u)};
	const auto layout = image.backing.state.layout;
	const auto access = layout == image.binding.attachment_layout
	                        ? image.binding.attachment_access
	                        : vk::AccessFlags2 {vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite};
	image.Download(std::span<const vk::BufferImageCopy>(&region, 1), vk::Buffer(pending.buffer), 0, bytes);
	auto& scheduler = context.GetCommandScheduler();
	Finish(context, scheduler.Current().Handle(), std::move(pending), name,
	       fmt::format(",\"image_format\":\"{}\",\"width\":{},\"height\":{},\"depth\":{},\"texel_bytes\":{},\"level\":{}{}",
	                   vk::to_string(image.backing.format), mip.width, mip.height, std::max(mip.depth, 1u), texel, level, meta));
	if (layout != vk::ImageLayout::eUndefined) {
		image.Transit(layout, access, std::nullopt, scheduler.Current().Handle());
	}
	return name;
}

void CopyGuest(RenderContext& context, uint64_t address, uint64_t bytes, const std::string& name, const std::string& meta) {
	if (address == 0 || bytes == 0 || !context.IsMapped(address, bytes) || context.GetBufferCache().HasGpuDirtyBytes(address, bytes)) {
		return;
	}
	if (g_spent + bytes > Settings().budget) return;
	g_spent += bytes;
	std::ofstream file(Settings().directory / name, std::ios::binary | std::ios::trunc);
	file.write(reinterpret_cast<const char*>(address), static_cast<std::streamsize>(bytes));
	WriteIndex(fmt::format("{{\"kind\":\"file\",\"file\":\"{}\",\"bytes\":{},\"complete\":true,\"settled\":true,\"guest\":\"{:x}\"{}}}",
	                       name, bytes, address, meta));
}

std::string DescribeWriter(uint64_t address) {
	const auto found = g_writers.find(address);
	if (found == g_writers.end()) return "null";
	const auto& writer = found->second;
	return fmt::format("{{\"{}\":\"{:016x}\",\"ops_ago\":{},\"flips_ago\":{},\"tick\":{}}}", writer.draw ? "draw" : "dispatch",
	                   writer.hash, g_op - writer.op, g_flip - writer.flip, writer.tick);
}

void NoteWriter(RenderContext& context, ImageId id, uint64_t hash, bool draw) {
	if (!id) return;
	const uint64_t address = context.GetTextureCache().GetImage(id).info.data.address;
	g_writers[address]     = {hash, g_op, context.GetCommandScheduler().CurrentTick(), g_flip, draw};
}

struct Bound {
	ImageId           id;
	vk::ImageLayout   layout     = vk::ImageLayout::eUndefined;
	vk::Format        format     = vk::Format::eUndefined;
	vk::ImageViewType view_type  = vk::ImageViewType::e2D;
	uint32_t          base_level = 0;
	uint32_t          index      = 0;
	const char*       source     = "";
};

void AddHeap(RenderContext& context, const ShaderModule* module, const char* source, std::vector<Bound>& bound) {
	if (module == nullptr || module->plan == nullptr) return;
	const auto& heap = context.GetImageHeap();
	for (uint32_t i = 0; i < module->plan->info.images.size(); ++i) {
		const auto image = heap.FindActiveListImage(module->plan, i);
		if (image.image) bound.push_back({image.image, image.layout, image.format, image.view_type, image.base_level, i, source});
	}
}

bool Listed(uint64_t hash) {
	const auto& programs = Settings().plan.programs;
	return std::find(programs.begin(), programs.end(), hash) != programs.end();
}

}

std::optional<Plan> Parse(std::string_view text) {
	Plan       plan;
	const auto at   = text.find('@');
	auto       list = text.substr(0, at);
	for (;;) {
		const auto comma = list.find(',');
		auto       entry = list.substr(0, comma);
		if (entry.starts_with("0x") || entry.starts_with("0X")) entry.remove_prefix(2);
		uint64_t hash = 0;
		const auto [end, error] = std::from_chars(entry.data(), entry.data() + entry.size(), hash, 16);
		if (entry.empty() || error != std::errc {} || end != entry.data() + entry.size() || hash == 0) return std::nullopt;
		plan.programs.push_back(hash);
		if (comma == std::string_view::npos) break;
		list = list.substr(comma + 1);
	}
	if (at != std::string_view::npos) {
		const auto rest  = text.substr(at + 1);
		const auto times = rest.find('x');
		if (times == std::string_view::npos || !ParseNumber(rest.substr(0, times), plan.every) ||
		    !ParseNumber(rest.substr(times + 1), plan.frames) || plan.every == 0) {
			return std::nullopt;
		}
	}
	return plan;
}

bool Captured(const Plan& plan, uint32_t frame) noexcept {
	return frame % plan.every == 0 && frame / plan.every < plan.frames;
}

bool On() noexcept {
	return !Settings().plan.programs.empty();
}

void AtFlip() {
	if (!On()) return;
	const std::lock_guard lock(g_mutex);
	++g_flip;
	g_frame_draws.clear();
}

void BeforeDraw(RenderContext& context, CommandBuffer& buffer, const ShaderModule* ps, const PreparedBindings* pixel,
                std::span<const uint32_t> user, std::span<const RenderColorInfo> colors, const DrawFacts& facts) {
	const auto& config = Settings();
	if (!On()) return;
	const std::lock_guard lock(g_mutex);
	Poll(context);
	++g_op;
	const uint64_t hash = ps != nullptr ? ps->info.shader_hash : 0;
	if (ps != nullptr && Listed(hash)) {
		if (g_first == UINT32_MAX) {
			g_first = g_flip;
			Log::WriteToConsoleAndLog(fmt::format("[kyty-hang-capture] first listed draw ({:016x}) at flip {}\n", hash, g_flip));
		}
		const uint32_t frame      = g_flip - g_first;
		const uint32_t frame_draw = g_frame_draws[hash]++;
		const bool     capture    = Captured(config.plan, frame) && frame_draw < DrawsPerFrame;
		const uint64_t sequence   = ++g_sequence;
		const uint64_t tick       = context.GetCommandScheduler().CurrentTick();
		const auto     stem       = fmt::format("d{:05}-{:016x}", sequence, hash);
		auto&          cache      = context.GetTextureCache();
		std::string    targets;
		for (const auto& target: colors) {
			auto&      image  = cache.GetImage(target.image_id);
			const auto extent = image.info.MipExtent(target.desc.view_info.base_level);
			targets += fmt::format("{}{{\"slot\":{},\"address\":\"{:x}\",\"format\":\"{}\",\"width\":{},\"height\":{}}}",
			                       targets.empty() ? "" : ",", target.target_slot, image.info.data.address,
			                       vk::to_string(image.backing.format), extent.width, extent.height);
		}
		std::string sgprs;
		for (size_t i = 0; i < user.size(); ++i) sgprs += fmt::format("{}{}", i == 0 ? "" : ",", user[i]);
		std::vector<Bound> bound;
		AddHeap(context, ps, "heap", bound);
		AddHeap(context, ps->plain.get(), "plain", bound);
		if (pixel != nullptr) {
			for (uint32_t i = 0; i < pixel->images.size(); ++i) {
				const auto& binding = pixel->images[i];
				if (binding.image_id) {
					bound.push_back({binding.image_id, binding.layout, binding.desc.view_info.format, binding.desc.view_info.type,
					                 binding.desc.view_info.base_level, i, "binding"});
				}
			}
		}
		std::string images;
		for (const auto& entry: bound) {
			auto&      image   = cache.GetImage(entry.id);
			const auto extent  = image.info.MipExtent(entry.base_level);
			const auto address = image.info.data.address;
			std::string file   = "\"\"";
			if (capture && entry.view_type == vk::ImageViewType::e3D) {
				file = "\"" +
				       CopyImage(context, buffer, image, entry.base_level, fmt::format("{}-{}{:02}.raw", stem, entry.source, entry.index),
				                 fmt::format(",\"draw\":{},\"what\":\"image\",\"source\":\"{}\",\"index\":{},\"address\":\"{:x}\"",
				                             sequence, entry.source, entry.index, address)) +
				       "\"";
			}
			images += fmt::format(
			    "{}{{\"source\":\"{}\",\"index\":{},\"address\":\"{:x}\",\"serial\":{},\"format\":\"{}\",\"view_format\":\"{}\","
			    "\"view_type\":\"{}\",\"width\":{},\"height\":{},\"depth\":{},\"levels\":{},\"level\":{},\"layout\":\"{}\","
			    "\"writer\":{},\"file\":{}}}",
			    images.empty() ? "" : ",", entry.source, entry.index, address, image.serial, vk::to_string(image.backing.format),
			    vk::to_string(entry.format), vk::to_string(entry.view_type), extent.width, extent.height, extent.depth,
			    image.info.resources.levels, entry.base_level, vk::to_string(entry.layout), DescribeWriter(address), file);
		}
		std::string copies;
		if (capture) {
			const auto meta = [&](std::string_view what, size_t index) {
				return fmt::format(",\"draw\":{},\"what\":\"{}\",\"index\":{}", sequence, what, index);
			};
			if (facts.args) {
				copies += " args=" + CopyBuffer(context, buffer, facts.args, facts.args_offset, facts.args_bytes, stem + "-args.bin",
				                                meta("args", 0));
			}
			if (facts.count) {
				copies += " count=" + CopyBuffer(context, buffer, facts.count, facts.count_offset, 4, stem + "-count.bin", meta("count", 0));
			}
			if (pixel != nullptr) {
				for (size_t i = 0; i < pixel->buffers.size(); ++i) {
					const auto&    info  = pixel->buffers[i];
					const uint64_t guest = i < pixel->buffer_sources.size() ? pixel->buffer_sources[i].address : 0;
					const uint64_t size  = i < pixel->buffer_sources.size() ? pixel->buffer_sources[i].size : 0;
					copies += fmt::format(" ssbo{}=", i) +
					          CopyBuffer(context, buffer, info.buffer, info.offset, info.range, fmt::format("{}-ssbo{:02}.bin", stem, i),
					                     meta("ssbo", i) + fmt::format(",\"guest\":\"{:x}\",\"guest_size\":{}", guest, size));
				}
				for (size_t i = 0; i < pixel->uniform_buffers.size(); ++i) {
					const auto& info = pixel->uniform_buffers[i];
					copies += fmt::format(" ubo{}=", i) + CopyBuffer(context, buffer, info.buffer, info.offset, info.range,
					                                                 fmt::format("{}-ubo{:02}.bin", stem, i), meta("ubo", i));
				}
				copies += " srt=" + CopyBuffer(context, buffer, pixel->flattened_srt.buffer, pixel->flattened_srt.offset,
				                               pixel->flattened_srt.range, stem + "-srt.bin", meta("srt", 0));
				copies += " data=" + CopyBuffer(context, buffer, pixel->shader_data_buffer.buffer, pixel->shader_data_buffer.offset,
				                                pixel->shader_data_buffer.range, stem + "-data.bin", meta("data", 0));
				if (!pixel->shader_data.empty()) {
					const auto    name = stem + "-data-host.bin";
					std::ofstream file(config.directory / name, std::ios::binary | std::ios::trunc);
					file.write(reinterpret_cast<const char*>(pixel->shader_data.data()),
					           static_cast<std::streamsize>(pixel->shader_data.size() * sizeof(uint32_t)));
					WriteIndex(fmt::format("{{\"kind\":\"file\",\"file\":\"{}\",\"bytes\":{},\"complete\":true,\"settled\":true{}}}", name,
					                       pixel->shader_data.size() * sizeof(uint32_t), meta("data-host", 0)));
				}
			}
			for (size_t i = 0; i + 1 < user.size(); i += 2) {
				const uint64_t address = uint64_t {user[i]} | (uint64_t {user[i + 1]} << 32u);
				CopyGuest(context, address, TableBytes, fmt::format("{}-user{:02}.bin", stem, i), meta("user-table", i));
			}
		}
		const auto line = fmt::format(
		    "{{\"kind\":\"draw\",\"draw\":{},\"flip\":{},\"frame\":{},\"frame_draw\":{},\"op\":{},\"tick\":{},\"ps\":\"{:016x}\","
		    "\"vs\":\"{:016x}\",\"captured\":{},\"indexed\":{},\"mesh\":{},\"index_count\":{},\"instances\":{},\"indirect_count\":{},"
		    "\"indirect_stride\":{},\"depth\":\"{:x}\",\"targets\":[{}],\"user\":[{}],\"images\":[{}]}}",
		    sequence, g_flip, frame, frame_draw, g_op, tick, hash, facts.vs_hash, capture ? "true" : "false", facts.indexed ? 1 : 0,
		    facts.mesh ? 1 : 0, facts.index_count, facts.instance_count, facts.indirect_count, facts.indirect_stride,
		    facts.depth_address, targets, sgprs, images);
		WriteIndex(line);
		g_recent.push_back(fmt::format("draw {} flip {} tick {} op {} ps {:016x} captured {}{}", sequence, g_flip, tick, g_op, hash,
		                               capture ? 1 : 0, copies));
		if (g_recent.size() > RecentDraws) g_recent.pop_front();
	}
	for (const auto& color: colors) NoteWriter(context, color.image_id, hash, true);
}

void AfterDispatch(RenderContext& context, const ShaderModule& module, const PreparedBindings& bindings) {
	if (!On()) return;
	const std::lock_guard lock(g_mutex);
	Poll(context);
	++g_op;
	const uint64_t hash   = module.info.shader_hash;
	const auto&    images = module.info.info.images;
	for (uint32_t i = 0; i < images.size() && i < bindings.images.size(); ++i) {
		if (images[i].written) NoteWriter(context, bindings.images[i].image_id, hash, false);
	}
	if (module.plan != nullptr) {
		const auto& heap = context.GetImageHeap();
		const auto& plan = module.plan->info.images;
		for (uint32_t i = 0; i < plan.size(); ++i) {
			if (plan[i].written) NoteWriter(context, heap.FindActiveListImage(module.plan, i).image, hash, false);
		}
	}
}

}
