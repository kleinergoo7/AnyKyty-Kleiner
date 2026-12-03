#include "graphics/host_gpu/renderer/drawReplay.h"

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
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Libs::Graphics::DrawReplay {

namespace {

constexpr uint64_t InputLimit      = 1ull << 20u;
constexpr uint64_t TableLimit      = 16ull << 20u;
constexpr uint64_t TableBudget     = 96ull << 20u;
constexpr uint64_t DefaultBudget   = 640ull << 20u;
constexpr uint32_t DefaultFirst    = 30;
constexpr uint32_t DefaultEvery    = 40;
constexpr uint32_t DefaultWindows  = 6;
constexpr uint32_t DrawsPerWindow  = 32;

struct Box {
	uint32_t x      = 0;
	uint32_t y      = 0;
	uint32_t width  = 0;
	uint32_t height = 0;
};

struct Config {
	uint64_t              hash    = 0;
	uint32_t              first   = DefaultFirst;
	uint32_t              every   = DefaultEvery;
	uint32_t              windows = DefaultWindows;
	uint32_t              slots   = 1u;
	uint64_t              budget  = DefaultBudget;
	Box                   box;
	std::filesystem::path directory;
};

bool ParseNumber(std::string_view text, uint32_t& out) {
	int base = 10;
	if (text.starts_with("0x") || text.starts_with("0X")) {
		text.remove_prefix(2);
		base = 16;
	}
	const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out, base);
	return !text.empty() && error == std::errc {} && end == text.data() + text.size();
}

const Config& Settings() {
	static const Config config = [] {
		Config      result;
		const char* value = std::getenv("KYTY_DRAW_REPLAY");
		if (value == nullptr || *value == '\0') return result;
		const auto bad = [value] {
			EXIT("KYTY_DRAW_REPLAY must be <pixel shader hash>[@<first frame>+<every>x<windows>], not %s\n", value);
		};
		std::string_view text(value);
		const auto       at        = text.find('@');
		auto             hash_text = text.substr(0, at);
		if (hash_text.starts_with("0x") || hash_text.starts_with("0X")) hash_text.remove_prefix(2);
		const auto [hend, herror] = std::from_chars(hash_text.data(), hash_text.data() + hash_text.size(), result.hash, 16);
		if (herror != std::errc {} || hend != hash_text.data() + hash_text.size() || result.hash == 0) bad();
		if (at != std::string_view::npos) {
			const auto plan  = text.substr(at + 1);
			const auto plus  = plan.find('+');
			const auto times = plan.find('x');
			if (plus == std::string_view::npos || times == std::string_view::npos || times < plus ||
			    !ParseNumber(plan.substr(0, plus), result.first) ||
			    !ParseNumber(plan.substr(plus + 1, times - plus - 1), result.every) ||
			    !ParseNumber(plan.substr(times + 1), result.windows) || result.every == 0) {
				bad();
			}
		}
		const char* directory = std::getenv("KYTY_PRESENT_CAPTURE_DIR");
		if (directory == nullptr || *directory == '\0') {
			EXIT("KYTY_DRAW_REPLAY needs KYTY_PRESENT_CAPTURE_DIR for its trigger files and its readbacks\n");
		}
		result.directory = std::filesystem::path(directory) / "replay";
		std::error_code error;
		std::filesystem::create_directories(result.directory, error);
		if (const char* slots = std::getenv("KYTY_DRAW_REPLAY_TARGETS"); slots != nullptr && *slots != '\0') {
			result.slots = 0;
			std::string_view rest(slots);
			while (!rest.empty()) {
				const auto comma = rest.find(',');
				uint32_t   slot  = 0;
				if (!ParseNumber(rest.substr(0, comma), slot) || slot >= 32) {
					EXIT("KYTY_DRAW_REPLAY_TARGETS must list colour target slots separated by commas, not %s\n", slots);
				}
				result.slots |= 1u << slot;
				rest = comma == std::string_view::npos ? std::string_view {} : rest.substr(comma + 1);
			}
		}
		if (const char* box = std::getenv("KYTY_DRAW_REPLAY_BOX"); box != nullptr && *box != '\0') {
			std::string_view rest(box);
			uint32_t         fields[4] {};
			for (uint32_t i = 0; i < 4; ++i) {
				const auto comma = rest.find(',');
				if ((comma == std::string_view::npos) != (i == 3) || !ParseNumber(rest.substr(0, comma), fields[i])) {
					EXIT("KYTY_DRAW_REPLAY_BOX must be <x>,<y>,<width>,<height>, not %s\n", box);
				}
				rest = comma == std::string_view::npos ? std::string_view {} : rest.substr(comma + 1);
			}
			if (fields[2] == 0 || fields[3] == 0) EXIT("KYTY_DRAW_REPLAY_BOX needs a width and a height, not %s\n", box);
			result.box = {fields[0], fields[1], fields[2], fields[3]};
		}
		if (const char* budget = std::getenv("KYTY_DRAW_REPLAY_MIB"); budget != nullptr && *budget != '\0') {
			uint32_t mib = 0;
			if (!ParseNumber(budget, mib) || mib == 0) EXIT("KYTY_DRAW_REPLAY_MIB must be a positive size, not %s\n", budget);
			result.budget = uint64_t {mib} << 20u;
		}
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-draw-replay] pixel shader {:016x}: from the {}th frame that draws it, every {} such frames, {} "
		    "windows of one frame (odd windows as they come, even ones behind a full barrier); each of its draws in a "
		    "window is drawn, read back, drawn again over its own result and read back again; inputs and heap slots "
		    "are saved in {} ({} MiB per window); {}/replay.start and replay-barrier.start arm the next frame\n",
		    result.hash, result.first, result.every, result.windows, result.directory.string(), result.budget >> 20u,
		    directory));
		return result;
	}();
	return config;
}

struct Pending {
	VkBuffer       buffer     = VK_NULL_HANDLE;
	VmaAllocation  allocation = VK_NULL_HANDLE;
	const uint8_t* data       = nullptr;
	uint64_t       bytes      = 0;
	uint64_t       tick       = 0;
	std::string    name;
	std::string    meta;
};

std::mutex                                       g_mutex;
std::vector<Pending>                             g_pending;
std::set<std::pair<VkBuffer, vk::DeviceAddress>> g_tables;
uint64_t                                         g_spent       = 0;
uint64_t                                         g_table_bytes = 0;
uint32_t                                         g_seen        = 0;
uint32_t                                         g_done        = 0;
uint32_t                                         g_window      = 0;
uint32_t                                         g_draws       = 0;
uint32_t                                         g_flip        = 0;
bool                                             g_drawn       = false;
bool                                             g_armed       = false;
bool                                             g_barrier     = false;
bool                                             g_kept        = false;
bool                                             g_slots       = false;

uint32_t TexelBytes(vk::Format format) {
	switch (format) {
		case vk::Format::eR8Unorm:
		case vk::Format::eR8Uint: return 1;
		case vk::Format::eR16Sfloat:
		case vk::Format::eR16Uint:
		case vk::Format::eR16Unorm:
		case vk::Format::eR8G8Unorm: return 2;
		case vk::Format::eR32Uint:
		case vk::Format::eR32Sfloat:
		case vk::Format::eE5B9G9R9UfloatPack32:
		case vk::Format::eB10G11R11UfloatPack32:
		case vk::Format::eR8G8B8A8Unorm:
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
	std::ofstream index(Settings().directory / "replay.jsonl", std::ios::app);
	index << line << '\n';
}

void Poll(RenderContext& context) {
	if (g_pending.empty()) return;
	auto&       scheduler = context.GetCommandScheduler();
	auto&       graphics  = context.GetGraphics();
	const auto& config    = Settings();
	for (auto it = g_pending.begin(); it != g_pending.end();) {
		if (!scheduler.IsFree(it->tick)) {
			++it;
			continue;
		}
		const bool readable = vmaInvalidateAllocation(graphics.allocator, it->allocation, 0, it->bytes) == VK_SUCCESS;
		if (readable) {
			std::ofstream file(config.directory / it->name, std::ios::binary | std::ios::trunc);
			file.write(reinterpret_cast<const char*>(it->data), static_cast<std::streamsize>(it->bytes));
			WriteIndex(it->meta);
		} else {
			Log::WriteToConsoleAndLog(fmt::format("[kyty-draw-replay] could not read {}\n", it->name));
		}
		vmaDestroyBuffer(graphics.allocator, it->buffer, it->allocation);
		it = g_pending.erase(it);
	}
}

bool HostBuffer(RenderContext& context, uint64_t bytes, Pending& pending) {
	if (bytes == 0 || g_spent + bytes > Settings().budget) return false;
	auto&              graphics = context.GetGraphics();
	VkBufferCreateInfo create {};
	create.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	create.size  = bytes;
	create.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo allocation_info {};
	allocation_info.usage = VMA_MEMORY_USAGE_AUTO;
	allocation_info.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
	VmaAllocationInfo info {};
	if (vmaCreateBuffer(graphics.allocator, &create, &allocation_info, &pending.buffer, &pending.allocation, &info) !=
	    VK_SUCCESS) {
		return false;
	}
	pending.data = static_cast<const uint8_t*>(info.pMappedData);
	if (pending.data == nullptr) {
		vmaDestroyBuffer(graphics.allocator, pending.buffer, pending.allocation);
		return false;
	}
	pending.bytes = bytes;
	g_spent += bytes;
	return true;
}

void HostReadBarrier(CommandRecorder recorder) {
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead;
	recorder.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, 1, &after, 0,
	                         nullptr, 0, nullptr);
}

std::string CopyRange(RenderContext& context, CommandBuffer& buffer, vk::Buffer source, uint64_t offset,
                      uint64_t range, uint64_t limit, const std::string& name, const std::string& meta) {
	if (!source) return "none";
	if (range == VK_WHOLE_SIZE) return "whole";
	const uint64_t bytes = std::min(range, limit);
	Pending        pending;
	if (!HostBuffer(context, bytes, pending)) return "budget";
	buffer.EndRendering();
	const auto        recorder = buffer.Handle();
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask = vk::AccessFlagBits::eTransferRead;
	recorder.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, 1,
	                         &before, 0, nullptr, 0, nullptr);
	const vk::BufferCopy region {offset, 0, bytes};
	recorder.copyBuffer(source, vk::Buffer(pending.buffer), 1, &region);
	HostReadBarrier(recorder);
	pending.tick = context.GetCommandScheduler().CurrentTick();
	pending.name = name;
	pending.meta = fmt::format("{{\"file\":\"{}\",\"bytes\":{},\"offset\":{},\"range\":{}{}}}", name, bytes, offset,
	                           range, meta);
	g_pending.push_back(std::move(pending));
	return name;
}

std::string ReadTarget(RenderContext& context, const RenderColorInfo& target, const std::string& name,
                       const std::string& meta) {
	auto& image = context.GetTextureCache().GetImage(target.image_id);
	if (image.info.samples != 1) return "multisampled";
	if (!image.backing.subresource_states.empty()) return "subresources";
	const uint32_t texel = TexelBytes(image.backing.format);
	if (texel == 0) return fmt::format("format {}", vk::to_string(image.backing.format));
	const auto& view = target.desc.view_info;
	const auto  mip  = image.info.MipExtent(view.base_level);
	Box         area = {0, 0, mip.width, mip.height};
	const auto& box  = Settings().box;
	if (box.width != 0) {
		if (box.x >= mip.width || box.y >= mip.height) return "outside";
		area = {box.x, box.y, std::min(box.width, mip.width - box.x), std::min(box.height, mip.height - box.y)};
	}
	const uint64_t bytes = uint64_t {area.width} * area.height * texel;
	Pending        pending;
	if (mip.depth != 1 || !HostBuffer(context, bytes, pending)) return "budget";
	vk::BufferImageCopy region {};
	region.imageSubresource = {vk::ImageAspectFlagBits::eColor, view.base_level, view.base_layer, 1};
	region.imageOffset      = vk::Offset3D {static_cast<int32_t>(area.x), static_cast<int32_t>(area.y), 0};
	region.imageExtent      = vk::Extent3D {area.width, area.height, 1};
	const auto layout = image.backing.state.layout;
	const auto access = layout == image.binding.attachment_layout
	                        ? image.binding.attachment_access
	                        : vk::AccessFlags2 {vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite};
	image.Download(std::span<const vk::BufferImageCopy>(&region, 1), vk::Buffer(pending.buffer), 0, bytes);
	auto& scheduler = context.GetCommandScheduler();
	HostReadBarrier(scheduler.Current().Handle());
	if (layout != vk::ImageLayout::eUndefined) {
		image.Transit(layout, access, std::nullopt, scheduler.Current().Handle());
	}
	pending.tick = scheduler.CurrentTick();
	pending.name = name;
	pending.meta = fmt::format(
	    "{{\"file\":\"{}\",\"image_address\":\"{:x}\",\"serial\":{},\"image_format\":\"{}\",\"width\":{},\"height\":{},"
	    "\"texel_bytes\":{},\"x\":{},\"y\":{},\"level\":{},\"layer\":{}{}}}",
	    name, image.info.data.address, image.serial, vk::to_string(image.backing.format), area.width, area.height, texel,
	    area.x, area.y, view.base_level, view.base_layer, meta);
	g_pending.push_back(std::move(pending));
	return name;
}

void SaveSlots(RenderContext& context) {
	const auto    name = fmt::format("w{:02}-heap-slots.jsonl", g_window);
	std::ofstream file(Settings().directory / name, std::ios::trunc);
	uint32_t      count = 0;
	context.GetImageHeap().ForEachSlot([&](const ImageHeap::SlotState& slot) {
		file << fmt::format(
		    "{{\"index\":{},\"state\":{},\"kind\":{},\"refs\":{},\"generation\":{},\"serial\":{},\"format\":\"{}\","
		    "\"view_type\":\"{}\",\"level\":{},\"layer\":{},\"profile\":{},\"table\":{},\"freed\":{},\"parked\":{},"
		    "\"view\":{},\"words\":[",
		    slot.index, slot.state, slot.kind, slot.refs, slot.generation, slot.serial, vk::to_string(slot.format),
		    vk::to_string(slot.view_type), slot.base_level, slot.base_layer, slot.profile, slot.table ? 1 : 0,
		    slot.freed ? 1 : 0, slot.parked ? 1 : 0, slot.has_view ? 1 : 0);
		for (uint32_t i = 0; i < slot.value->dword_count; ++i) {
			file << (i == 0 ? "" : ",") << slot.value->dwords[i];
		}
		file << "]}\n";
		++count;
	});
	Log::WriteToConsoleAndLog(fmt::format("[kyty-draw-replay] window {} {} heap slots in {}\n", g_window, count, name));
}

void SaveInputs(RenderContext& context, CommandBuffer& buffer, const PreparedBindings& pixel, const std::string& stem) {
	std::string line = fmt::format("[kyty-draw-replay] window {} {} inputs:", g_window, stem);
	for (size_t i = 0; i < pixel.buffers.size(); ++i) {
		const auto&    info    = pixel.buffers[i];
		const uint64_t guest   = i < pixel.buffer_sources.size() ? pixel.buffer_sources[i].address : 0;
		const uint64_t size    = i < pixel.buffer_sources.size() ? pixel.buffer_sources[i].size : 0;
		const auto     meta    = fmt::format(",\"kind\":\"ssbo\",\"element\":{},\"guest\":\"{:x}\",\"guest_size\":{}", i,
		                                     guest, size);
		line += " ssbo" + std::to_string(i) + "=" +
		        CopyRange(context, buffer, info.buffer, info.offset, info.range, InputLimit,
		                  fmt::format("{}-ssbo{:02}.bin", stem, i), meta);
		const uint64_t host = std::min(size, InputLimit);
		if (guest != 0 && host != 0 && context.IsMapped(guest, host) &&
		    !context.GetBufferCache().HasGpuDirtyBytes(guest, host)) {
			const auto    name = fmt::format("{}-ssbo{:02}-guest.bin", stem, i);
			std::ofstream file(Settings().directory / name, std::ios::binary | std::ios::trunc);
			file.write(reinterpret_cast<const char*>(guest), static_cast<std::streamsize>(host));
			WriteIndex(fmt::format("{{\"file\":\"{}\",\"bytes\":{},\"kind\":\"guest\",\"element\":{},\"guest\":\"{:x}\"}}",
			                       name, host, i, guest));
		}
	}
	for (size_t i = 0; i < pixel.uniform_buffers.size(); ++i) {
		const auto& info = pixel.uniform_buffers[i];
		line += " ubo" + std::to_string(i) + "=" +
		        CopyRange(context, buffer, info.buffer, info.offset, info.range, InputLimit,
		                  fmt::format("{}-ubo{:02}.bin", stem, i), fmt::format(",\"kind\":\"ubo\",\"element\":{}", i));
	}
	line += " srt=" + CopyRange(context, buffer, pixel.flattened_srt.buffer, pixel.flattened_srt.offset,
	                            pixel.flattened_srt.range, InputLimit, stem + "-srt.bin", ",\"kind\":\"srt\"");
	line += " data=" + CopyRange(context, buffer, pixel.shader_data_buffer.buffer, pixel.shader_data_buffer.offset,
	                             pixel.shader_data_buffer.range, InputLimit, stem + "-data.bin", ",\"kind\":\"data\"");
	if (!pixel.shader_data.empty()) {
		const auto    name = stem + "-data-host.bin";
		std::ofstream file(Settings().directory / name, std::ios::binary | std::ios::trunc);
		file.write(reinterpret_cast<const char*>(pixel.shader_data.data()),
		           static_cast<std::streamsize>(pixel.shader_data.size() * sizeof(uint32_t)));
		WriteIndex(fmt::format("{{\"file\":\"{}\",\"bytes\":{},\"kind\":\"data-host\"}}", name,
		                       pixel.shader_data.size() * sizeof(uint32_t)));
	}
	auto tables = context.GetImageHeap().TakeTables();
	for (const auto& table: tables) {
		const auto key = std::make_pair(static_cast<VkBuffer>(table.buffer), table.address);
		if (g_tables.contains(key) || g_table_bytes >= TableBudget) continue;
		g_tables.insert(key);
		const uint64_t bytes = std::min(table.size, TableLimit);
		g_table_bytes += bytes;
		const auto meta = fmt::format(",\"kind\":\"{}\",\"device_address\":\"{:x}\",\"size\":{},\"guest\":\"{:x}\","
		                              "\"guest_size\":{}",
		                              table.list ? "list" : "view", table.address, table.size, table.guest_base,
		                              table.guest_size);
		line += fmt::format(" {}@{:x}=", table.list ? "list" : "view", table.address) +
		        CopyRange(context, buffer, table.buffer, 0, bytes, TableLimit,
		                  fmt::format("w{:02}-table-{:x}.bin", g_window, table.address), meta);
	}
	Log::WriteToConsoleAndLog(line + "\n");
}

}

bool On() noexcept {
	return Settings().hash != 0;
}

void AtFlip() {
	if (!On()) return;
	const auto&           config = Settings();
	const std::lock_guard lock(g_mutex);
	++g_flip;
	if (g_armed) {
		g_armed = false;
		if (g_draws != 0) {
			++g_done;
			Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty-draw-replay] window {} closed at flip {}: {} draws replayed, {} MiB read back\n", g_window, g_flip,
			    g_draws, g_spent >> 20u));
		}
	}
	if (g_drawn) ++g_seen;
	g_drawn = false;
	std::error_code error;
	const auto      root    = config.directory.parent_path();
	const bool      plain   = std::filesystem::remove(root / "replay.start", error);
	const bool      barrier = std::filesystem::remove(root / "replay-barrier.start", error);
	const bool      planned = g_done < config.windows && g_seen >= config.first + g_done * config.every;
	if (plain || barrier || planned) {
		g_armed   = true;
		g_barrier = barrier || (!plain && planned && (g_done & 1u) != 0);
		g_draws   = 0;
		g_spent   = 0;
		g_table_bytes = 0;
		g_slots   = false;
		g_tables.clear();
		++g_window;
		Log::WriteToConsoleAndLog(fmt::format("[kyty-draw-replay] window {} armed at flip {} ({} frames with {:016x}), {}\n",
		                                      g_window, g_flip, g_seen, config.hash,
		                                      g_barrier ? "full barrier before each draw" : "draws as they come"));
	}
}

bool Wanted(RenderContext& context, uint64_t ps_hash) {
	const auto&           config = Settings();
	const std::lock_guard lock(g_mutex);
	Poll(context);
	if (!g_kept) {
		g_kept = true;
		context.GetImageHeap().KeepTables(true);
	}
	if (ps_hash != config.hash) return false;
	g_drawn = true;
	return g_armed && g_draws < DrawsPerWindow && g_spent < config.budget;
}

bool BarrierFirst() noexcept {
	return g_barrier;
}

void Barrier(CommandBuffer& buffer) {
	buffer.EndRendering();
	vk::MemoryBarrier full {};
	full.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	full.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	buffer.Handle().pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands, {},
	                                1, &full, 0, nullptr, 0, nullptr);
}

void AfterDraw(RenderContext& context, CommandBuffer& buffer, std::span<const RenderColorInfo> colors,
               const PreparedBindings* pixel, const DrawFacts& facts, uint32_t pass) {
	const auto&           config = Settings();
	const std::lock_guard lock(g_mutex);
	if (pass == 1) {
		++g_draws;
		if (!g_slots) {
			g_slots = true;
			SaveSlots(context);
		}
	}
	const auto  stem = fmt::format("w{:02}-d{:02}", g_window, g_draws);
	std::string targets;
	for (const auto& target: colors) {
		auto& image = context.GetTextureCache().GetImage(target.image_id);
		targets += fmt::format("{}{{\"slot\":{},\"address\":\"{:x}\",\"format\":\"{}\"}}", targets.empty() ? "" : ",",
		                       target.target_slot, image.info.data.address, vk::to_string(image.backing.format));
	}
	const auto meta = fmt::format(",\"window\":{},\"draw\":{},\"pass\":{},\"barrier\":{},\"ps\":\"{:016x}\",\"vs\":\"{:016x}\"",
	                              g_window, g_draws, pass, g_barrier ? 1 : 0, facts.ps_hash, facts.vs_hash);
	if (pass == 1) {
		WriteIndex(fmt::format(
		    "{{\"kind\":\"draw\",\"window\":{},\"draw\":{},\"flip\":{},\"barrier\":{},\"ps\":\"{:016x}\",\"vs\":\"{:016x}\","
		    "\"depth\":\"{:x}\",\"indexed\":{},\"mesh\":{},\"index_count\":{},\"instances\":{},\"indirect\":{},"
		    "\"targets\":[{}]}}",
		    g_window, g_draws, g_flip, g_barrier ? 1 : 0, facts.ps_hash, facts.vs_hash, facts.depth_address,
		    facts.indexed ? 1 : 0, facts.mesh ? 1 : 0, facts.index_count, facts.instance_count, facts.indirect_count,
		    targets));
	}
	std::string line = fmt::format("[kyty-draw-replay] window {} draw {} pass {}:", g_window, g_draws, pass);
	for (const auto& target: colors) {
		if (target.target_slot >= 32 || (config.slots & (1u << target.target_slot)) == 0) continue;
		buffer.EndRendering();
		line += fmt::format(" s{}=", target.target_slot) +
		        ReadTarget(context, target, fmt::format("{}-p{}-s{}.raw", stem, pass, target.target_slot),
		                   meta + fmt::format(",\"kind\":\"target\",\"slot\":{}", target.target_slot));
	}
	Log::WriteToConsoleAndLog(line + "\n");
	if (pass == 1 && pixel != nullptr) {
		SaveInputs(context, buffer, *pixel, stem);
	}
}

}
