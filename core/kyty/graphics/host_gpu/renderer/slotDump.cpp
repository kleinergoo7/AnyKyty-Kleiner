#include "graphics/host_gpu/renderer/slotDump.h"

#include "common/assert.h"
#include "common/logging/log.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/imageHeap.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineStoreTypes.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Libs::Graphics::SlotDump {

namespace {

constexpr uint32_t LogsPerWindow   = 2;
constexpr uint64_t ReadbackLimit   = 256ull << 20u;
constexpr uint64_t TraceBudget     = 384ull << 20u;

struct Slot {
	uint32_t sgpr   = 0;
	uint32_t offset = 0;
};

struct Box {
	uint32_t x      = 0;
	uint32_t y      = 0;
	uint32_t width  = 0;
	uint32_t height = 0;
};

struct Config {
	std::unordered_map<uint64_t, std::vector<Slot>> programs;
	std::unordered_map<uint64_t, std::vector<Slot>> before;
	std::filesystem::path                           directory;
	Box                                             box;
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
		const char* value = std::getenv("KYTY_SLOT_DUMP");
		if (value == nullptr || *value == '\0') return result;
		const auto bad = [value] {
			EXIT("KYTY_SLOT_DUMP must list [<]<program hash>@s<sgpr>+<offset>[+<offset>...] entries separated by commas, not %s\n",
			     value);
		};
		std::string_view rest(value);
		while (!rest.empty()) {
			const auto comma = rest.find(',');
			const auto entry = rest.substr(0, comma);
			rest             = comma == std::string_view::npos ? std::string_view {} : rest.substr(comma + 1);
			if (entry.empty()) continue;
			const auto at = entry.find('@');
			if (at == std::string_view::npos) bad();
			auto       hash_text = entry.substr(0, at);
			const bool early     = hash_text.starts_with('<');
			if (early) hash_text.remove_prefix(1);
			if (hash_text.starts_with("0x") || hash_text.starts_with("0X")) hash_text.remove_prefix(2);
			uint64_t hash             = 0;
			const auto [hend, herror] = std::from_chars(hash_text.data(), hash_text.data() + hash_text.size(), hash, 16);
			if (herror != std::errc {} || hend != hash_text.data() + hash_text.size() || hash == 0) bad();
			auto slots = entry.substr(at + 1);
			if (!slots.starts_with('s')) bad();
			slots.remove_prefix(1);
			const auto plus = slots.find('+');
			uint32_t   sgpr = 0;
			if (plus == std::string_view::npos || !ParseNumber(slots.substr(0, plus), sgpr) ||
			    sgpr + 1 >= HW::UserSgprInfo::SGPRS_MAX) {
				bad();
			}
			auto  offsets = slots.substr(plus + 1);
			auto& list    = early ? result.before[hash] : result.programs[hash];
			while (!offsets.empty()) {
				const auto next   = offsets.find('+');
				uint32_t   offset = 0;
				if (!ParseNumber(offsets.substr(0, next), offset) || (offset & 3u) != 0) bad();
				list.push_back({sgpr, offset});
				offsets = next == std::string_view::npos ? std::string_view {} : offsets.substr(next + 1);
			}
		}
		const char* directory = std::getenv("KYTY_PRESENT_CAPTURE_DIR");
		if (directory == nullptr || *directory == '\0') {
			EXIT("KYTY_SLOT_DUMP needs KYTY_PRESENT_CAPTURE_DIR for its trigger file and its readbacks\n");
		}
		result.directory = directory;
		if (const char* box = std::getenv("KYTY_SLOT_DUMP_BOX"); box != nullptr && *box != '\0') {
			std::string_view text(box);
			uint32_t         fields[4] {};
			for (uint32_t i = 0; i < 4; ++i) {
				const auto comma = text.find(',');
				if ((comma == std::string_view::npos) != (i == 3) || !ParseNumber(text.substr(0, comma), fields[i])) {
					EXIT("KYTY_SLOT_DUMP_BOX must be <x>,<y>,<width>,<height>, not %s\n", box);
				}
				text = comma == std::string_view::npos ? std::string_view {} : text.substr(comma + 1);
			}
			if (fields[2] == 0 || fields[3] == 0) EXIT("KYTY_SLOT_DUMP_BOX needs a width and a height, not %s\n", box);
			result.box = {fields[0], fields[1], fields[2], fields[3]};
		}
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-slot-dump] {} programs after, {} before their dispatch; each {}/dump.start arms one frame: the listed "
		    "slots of the listed programs are decoded, matched to their bound host image and its last writer, and read "
		    "back once\n",
		    result.programs.size(), result.before.size(), result.directory.string()));
		return result;
	}();
	return config;
}

struct Writer {
	uint64_t hash = 0;
	uint64_t op   = 0;
	bool     draw = false;
};

struct Pending {
	VkBuffer       buffer     = VK_NULL_HANDLE;
	VmaAllocation  allocation = VK_NULL_HANDLE;
	const uint8_t* data       = nullptr;
	uint64_t       bytes      = 0;
	uint64_t       tick       = 0;
	std::string    name;
	std::string    meta;
};

struct Bound {
	ImageId         id;
	vk::ImageLayout layout = vk::ImageLayout::eUndefined;
	vk::Format      view   = vk::Format::eUndefined;
	uint32_t        level  = 0;
};

struct Watch {
	uint64_t window  = 0;
	bool     primary = false;
	bool     draw    = false;
	uint64_t hash    = 0;
	uint64_t first   = 0;
	uint64_t last    = 0;
	uint32_t count   = 0;
	uint64_t serial  = 0;
};

std::mutex                                g_mutex;
std::unordered_map<uint64_t, Writer>      g_writers;
std::unordered_map<uint64_t, uint32_t>    g_logged;
std::vector<Pending>                      g_pending;
std::unordered_map<uint64_t, Watch>       g_watch;
uint64_t                                  g_traced = 0;
uint64_t                                  g_op      = 0;
uint64_t                                  g_window  = 0;
uint32_t                                  g_files   = 0;
bool                                      g_armed   = false;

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
			std::ofstream index(config.directory / "slot-dump.jsonl", std::ios::app);
			index << it->meta << '\n';
		}
		Log::WriteToConsoleAndLog(
		    fmt::format("[kyty-slot-dump] {} {}\n", readable ? "wrote" : "could not read", it->name));
		vmaDestroyBuffer(graphics.allocator, it->buffer, it->allocation);
		it = g_pending.erase(it);
	}
}

std::string Readback(RenderContext& context, Image& image, const Bound& bound, uint64_t address,
                     std::string_view label, uint64_t hash, std::string_view slot, const Box* box = nullptr) {
	if (image.info.samples != 1) return " (no readback: multisampled)";
	if (!image.backing.subresource_states.empty()) return " (no readback: per-subresource layouts)";
	const uint32_t texel = TexelBytes(image.backing.format);
	if (texel == 0) return fmt::format(" (no readback: format {})", vk::to_string(image.backing.format));
	const auto mip    = image.info.MipExtent(bound.level);
	Box        area   = {0, 0, mip.width, mip.height};
	if (box != nullptr && box->width != 0) {
		if (box->x >= mip.width || box->y >= mip.height) return " (no readback: box outside the image)";
		area = {box->x, box->y, std::min(box->width, mip.width - box->x), std::min(box->height, mip.height - box->y)};
	}
	const uint64_t bytes = uint64_t {area.width} * area.height * texel;
	if (bytes == 0 || bytes > ReadbackLimit || mip.depth != 1) return " (no readback: size)";
	auto&              graphics = context.GetGraphics();
	VkBufferCreateInfo create {};
	create.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	create.size  = bytes;
	create.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo allocation_info {};
	allocation_info.usage = VMA_MEMORY_USAGE_AUTO;
	allocation_info.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
	Pending           pending;
	VmaAllocationInfo info {};
	if (vmaCreateBuffer(graphics.allocator, &create, &allocation_info, &pending.buffer, &pending.allocation, &info) !=
	    VK_SUCCESS) {
		return " (no readback: no host buffer)";
	}
	pending.data = static_cast<const uint8_t*>(info.pMappedData);
	if (pending.data == nullptr) {
		vmaDestroyBuffer(graphics.allocator, pending.buffer, pending.allocation);
		return " (no readback: buffer not mapped)";
	}
	const auto layout = image.backing.state.layout;
	vk::BufferImageCopy region {};
	region.imageSubresource = {vk::ImageAspectFlagBits::eColor, bound.level, 0, 1};
	region.imageOffset      = vk::Offset3D {static_cast<int32_t>(area.x), static_cast<int32_t>(area.y), 0};
	region.imageExtent      = vk::Extent3D {area.width, area.height, 1};
	image.Download(std::span<const vk::BufferImageCopy>(&region, 1), vk::Buffer(pending.buffer), 0, bytes);
	if (layout != vk::ImageLayout::eUndefined) {
		auto access = vk::AccessFlags2 {vk::AccessFlagBits2::eShaderRead};
		if (layout == vk::ImageLayout::eGeneral) access |= vk::AccessFlagBits2::eShaderWrite;
		image.Transit(layout, access, std::nullopt, context.GetCommandScheduler().Current().Handle());
	}
	pending.bytes = bytes;
	pending.tick  = context.GetCommandScheduler().CurrentTick();
	pending.name  = fmt::format("slot-{:03}-{:016x}{}-{}.raw", ++g_files, hash, label, slot);
	pending.meta  = fmt::format(
        "{{\"file\":\"{}\",\"program\":\"{:016x}\",\"kind\":\"{}\",\"slot\":\"{}\",\"window\":{},"
         "\"address\":\"{:x}\",\"image_format\":\"{}\",\"view_format\":\"{}\",\"width\":{},\"height\":{},"
         "\"texel_bytes\":{},\"level\":{},\"x\":{},\"y\":{}}}",
        pending.name, hash, label.empty() ? "after" : label.substr(1), slot, g_window, address,
        vk::to_string(image.backing.format),
        vk::to_string(bound.view), area.width, area.height, texel, bound.level, area.x, area.y);
	if (box != nullptr) g_traced += bytes;
	std::string result = " readback " + pending.name;
	g_pending.push_back(std::move(pending));
	return result;
}

void AddHeap(RenderContext& context, const ShaderModule* module, std::vector<Bound>& bound) {
	if (module == nullptr || module->plan == nullptr) return;
	const auto& heap = context.GetImageHeap();
	for (uint32_t i = 0; i < module->plan->info.images.size(); ++i) {
		const auto image = heap.FindActiveListImage(module->plan, i);
		if (image.image) bound.push_back({image.image, image.layout, image.format, image.base_level});
	}
}

void Inspect(RenderContext& context, const ShaderModule& module, std::span<const uint32_t> user,
             const std::vector<Slot>& slots, uint64_t op, bool draw, const PreparedBindings* bindings, bool early) {
	const uint64_t hash  = module.info.shader_hash;
	auto&          count = g_logged[early ? ~hash : hash];
	if (count >= LogsPerWindow) return;
	const bool readback = count == 0;
	++count;
	auto&              cache = context.GetTextureCache();
	std::vector<Bound> bound;
	if (bindings != nullptr) {
		for (const auto& binding: bindings->images) {
			if (binding.image_id) {
				bound.push_back({binding.image_id, binding.layout, binding.desc.view_info.format,
				                 binding.desc.view_info.base_level});
			}
		}
	}
	AddHeap(context, &module, bound);
	AddHeap(context, module.plain.get(), bound);
	for (size_t index = 0; index < slots.size(); ++index) {
		const auto& slot = slots[index];
		if (slot.sgpr + 1 >= user.size()) continue;
		const uint64_t table = uint64_t {user[slot.sgpr]} | (uint64_t {user[slot.sgpr + 1]} << 32u);
		std::string    line  = fmt::format("[kyty-slot-dump] window {} op {} {}{} {:016x} s{}+0x{:x} table={:x} bound={}",
		                                   g_window, op, early ? "before " : "", draw ? "draw" : "dispatch", hash,
		                                   slot.sgpr, slot.offset, table, bound.size());
		if (!context.IsMapped(table + slot.offset, sizeof(ShaderTextureResource))) {
			Log::WriteToConsoleAndLog(line + " unmapped table\n");
			continue;
		}
		ShaderTextureResource descriptor {};
		std::memcpy(descriptor.fields, reinterpret_cast<const void*>(table + slot.offset), sizeof(descriptor.fields));
		const uint64_t address = descriptor.Base40();
		line += fmt::format(" | desc addr={:x} fmt={} {}x{} tile={} type={} lv={}-{} sel={:03o}{:o}", address,
		                    static_cast<uint32_t>(descriptor.Format()), static_cast<uint32_t>(descriptor.Width5()) + 1u,
		                    static_cast<uint32_t>(descriptor.Height5()) + 1u,
		                    static_cast<uint32_t>(descriptor.TileMode()), static_cast<uint32_t>(descriptor.Type()),
		                    descriptor.BaseLevel(), descriptor.LastLevel(), descriptor.DstSelXYZ(), descriptor.DstSelW());
		const Bound* match = nullptr;
		for (const auto& candidate: bound) {
			const auto& image = cache.GetImage(candidate.id);
			if (image.info.data.address == address) {
				match = &candidate;
				break;
			}
		}
		if (match != nullptr) {
			auto&      image  = cache.GetImage(match->id);
			const auto extent = image.info.MipExtent(match->level);
			line += fmt::format(" | host serial={} size={:x} image_fmt={} view_fmt={} {}x{} levels={} layout={}",
			                    image.serial, image.info.data.size, vk::to_string(image.backing.format),
			                    vk::to_string(match->view), extent.width, extent.height, image.info.resources.levels,
			                    vk::to_string(match->layout));
		} else {
			line += " | no bound host image at that address";
		}
		if (const auto writer = g_writers.find(address); writer != g_writers.end()) {
			line += fmt::format(" | last writer {} {:016x}, {} operations earlier",
			                    writer->second.draw ? "draw" : "dispatch", writer->second.hash, op - writer->second.op);
		} else {
			line += " | no writer seen";
		}
		if (match != nullptr) {
			auto& watch = g_watch[address];
			if (watch.window == 0) watch.window = g_window;
			watch.primary = watch.primary || index == 0;
		}
		if (readback && match != nullptr) {
			line += Readback(context, cache.GetImage(match->id), *match, address, early ? "-before" : "", hash,
			                 fmt::format("s{}+0x{:x}", slot.sgpr, slot.offset));
		}
		Log::WriteToConsoleAndLog(line + "\n");
	}
}

void NoteWriter(RenderContext& context, ImageId id, uint64_t hash, uint64_t op, bool draw) {
	if (!id) return;
	g_writers[context.GetTextureCache().GetImage(id).info.data.address] = {hash, op, draw};
}

void CloseRun(uint64_t address, Watch& watch) {
	if (watch.count == 0) return;
	Log::WriteToConsoleAndLog(fmt::format(
	    "[kyty-slot-dump] window {} run {} {:016x} wrote {:x} {} times, operations {}..{}, host serial {}\n", g_window,
	    watch.draw ? "draw" : "dispatch", watch.hash, address, watch.count, watch.first, watch.last, watch.serial));
	watch.count = 0;
}

void TraceWrite(RenderContext& context, ImageId id, uint64_t hash, uint64_t op, bool draw) {
	if (!id || !g_armed || g_watch.empty()) return;
	auto&          image   = context.GetTextureCache().GetImage(id);
	const uint64_t address = image.info.data.address;
	const auto     found   = g_watch.find(address);
	if (found == g_watch.end() || found->second.window >= g_window) return;
	auto& watch = found->second;
	if (watch.count != 0 && watch.hash == hash && watch.draw == draw && watch.serial == image.serial) {
		++watch.count;
		watch.last = op;
		return;
	}
	CloseRun(address, watch);
	std::string line = fmt::format("[kyty-slot-dump] window {} op {} trace {} {:016x} starts writing {:x} serial {}",
	                               g_window, op, draw ? "draw" : "dispatch", hash, address, image.serial);
	if (watch.primary) {
		if (g_traced < TraceBudget) {
			const Bound bound {id, image.backing.state.layout, image.backing.format, 0};
			line += Readback(context, image, bound, address, "-trace", hash, fmt::format("{:x}-op{}", address, op),
			                 &Settings().box);
		} else {
			line += " (trace readbacks used up)";
		}
	}
	Log::WriteToConsoleAndLog(line + "\n");
	watch.draw   = draw;
	watch.hash   = hash;
	watch.first  = op;
	watch.last   = op;
	watch.count  = 1;
	watch.serial = image.serial;
}

void TraceDispatch(RenderContext& context, const ShaderModule& module, const PreparedBindings& bindings, uint64_t op) {
	const uint64_t hash   = module.info.shader_hash;
	const auto&    images = module.info.info.images;
	for (uint32_t i = 0; i < images.size() && i < bindings.images.size(); ++i) {
		if (images[i].written) TraceWrite(context, bindings.images[i].image_id, hash, op, false);
	}
	if (module.plan != nullptr) {
		const auto& heap = context.GetImageHeap();
		const auto& plan = module.plan->info.images;
		for (uint32_t i = 0; i < plan.size(); ++i) {
			if (plan[i].written) TraceWrite(context, heap.FindActiveListImage(module.plan, i).image, hash, op, false);
		}
	}
}

}

bool On() noexcept {
	return !Settings().programs.empty() || !Settings().before.empty();
}

void AtFlip() {
	const auto& config = Settings();
	if (!On()) return;
	std::error_code error;
	const bool      start = std::filesystem::remove(config.directory / "dump.start", error);
	const std::lock_guard lock(g_mutex);
	if (g_armed) {
		for (auto& [address, watch]: g_watch) {
			CloseRun(address, watch);
		}
		g_armed = false;
		Log::WriteToConsoleAndLog(fmt::format("[kyty-slot-dump] window {} closed at operation {}\n", g_window, g_op));
	}
	if (start) {
		g_armed = true;
		++g_window;
		g_logged.clear();
		g_traced = 0;
		Log::WriteToConsoleAndLog(fmt::format("[kyty-slot-dump] window {} armed at operation {}\n", g_window, g_op));
	}
}

void BeforeDraw(RenderContext& context, const ShaderModule* ps, std::span<const uint32_t> user,
                std::span<const RenderColorInfo> colors) {
	const auto& config = Settings();
	if (!On()) return;
	const std::lock_guard lock(g_mutex);
	Poll(context);
	const uint64_t op   = ++g_op;
	const uint64_t hash = ps != nullptr ? ps->info.shader_hash : 0;
	if (ps != nullptr && g_armed) {
		if (const auto found = config.programs.find(hash); found != config.programs.end()) {
			Inspect(context, *ps, user, found->second, op, true, nullptr, false);
		}
	}
	for (const auto& color: colors) {
		TraceWrite(context, color.image_id, hash, op, true);
		NoteWriter(context, color.image_id, hash, op, true);
	}
}

void BeforeDispatch(RenderContext& context, const ShaderModule& module, const PreparedBindings& bindings,
                    std::span<const uint32_t> user) {
	const auto& config = Settings();
	if (!On()) return;
	const std::lock_guard lock(g_mutex);
	if (!g_armed) return;
	if (const auto found = config.before.find(module.info.shader_hash); found != config.before.end()) {
		Inspect(context, module, user, found->second, g_op + 1, false, &bindings, true);
	}
	TraceDispatch(context, module, bindings, g_op + 1);
}

void AfterDispatch(RenderContext& context, const ShaderModule& module, const PreparedBindings& bindings,
                   std::span<const uint32_t> user) {
	const auto& config = Settings();
	if (!On()) return;
	const std::lock_guard lock(g_mutex);
	Poll(context);
	const uint64_t op   = ++g_op;
	const uint64_t hash = module.info.shader_hash;
	if (g_armed) {
		if (const auto found = config.programs.find(hash); found != config.programs.end()) {
			Inspect(context, module, user, found->second, op, false, &bindings, false);
		}
	}
	const auto& images = module.info.info.images;
	for (uint32_t i = 0; i < images.size() && i < bindings.images.size(); ++i) {
		if (images[i].written) NoteWriter(context, bindings.images[i].image_id, hash, op, false);
	}
	if (module.plan != nullptr) {
		const auto& heap = context.GetImageHeap();
		const auto& plan = module.plan->info.images;
		for (uint32_t i = 0; i < plan.size(); ++i) {
			if (!plan[i].written) continue;
			const auto image = heap.FindActiveListImage(module.plan, i);
			NoteWriter(context, image.image, hash, op, false);
		}
	}
}

}
