#include "graphics/host_gpu/renderer/image/imageTrace.h"

#include "common/logging/log.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/captureReadback.h"
#include "graphics/host_gpu/renderer/image/image.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

namespace Libs::Graphics {

namespace {

struct TraceSettings {
	bool                     enabled  = false;
	bool                     all      = false;
	bool                     readback = false;
	std::vector<GuestRange>  ranges;
	std::string              directory = "/tmp/opencode/kyty-image-trace";
};

[[nodiscard]] uint64_t ParseHex(std::string_view text) {
	while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
		text.remove_prefix(1);
	}
	if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
		text.remove_prefix(2);
	}
	uint64_t value = 0;
	for (const auto character: text) {
		const auto digit = [](char c) -> int {
			if (c >= '0' && c <= '9') return c - '0';
			if (c >= 'a' && c <= 'f') return c - 'a' + 10;
			if (c >= 'A' && c <= 'F') return c - 'A' + 10;
			return -1;
		}(character);
		if (digit < 0) break;
		value = value * 16u + static_cast<uint64_t>(digit);
	}
	return value;
}

[[nodiscard]] const TraceSettings& Settings() {
	static const TraceSettings settings = [] {
		TraceSettings result;
		const char*   trace = std::getenv("KYTY_IMAGE_TRACE");
		result.enabled      = trace != nullptr && *trace != '\0' && std::strcmp(trace, "0") != 0;
		const char* all = std::getenv("KYTY_IMAGE_TRACE_ALL");
		result.all      = all != nullptr && *all != '\0' && std::strcmp(all, "0") != 0;
		const char* readback = std::getenv("KYTY_IMAGE_TRACE_READBACK");
		result.readback      = readback != nullptr && *readback != '\0' && std::strcmp(readback, "0") != 0;
		if (const char* dir = std::getenv("KYTY_IMAGE_TRACE_DIR");
		    dir != nullptr && *dir != '\0') {
			result.directory = dir;
		}
		std::string_view addresses = "0xfbd7e10000";
		if (const char* value = std::getenv("KYTY_IMAGE_TRACE_ADDR");
		    value != nullptr && *value != '\0') {
			addresses = value;
		}
		size_t begin = 0;
		while (begin <= addresses.size()) {
			auto end = addresses.find_first_of(",; ", begin);
			if (end == std::string_view::npos) end = addresses.size();
			const auto token = addresses.substr(begin, end - begin);
			if (!token.empty()) {
				const auto address = ParseHex(token);
				if (address != 0) {
					// A traced address is matched against image footprints, so a
					// range that merely contains it is also reported.
					result.ranges.push_back({address, 1});
				}
			}
			begin = end + 1;
		}
		return result;
	}();
	return settings;
}

[[nodiscard]] bool Matches(uint64_t address, uint64_t size) {
	const auto& settings = Settings();
	if (!settings.enabled) return false;
	if (settings.all) return true;
	for (const auto& range: settings.ranges) {
		const auto end = size > UINT64_MAX - address ? UINT64_MAX : address + size;
		if (range.address >= address && range.address < end) return true;
	}
	return false;
}

void Line(std::string text) {
	Log::WriteToConsoleAndLog(fmt::format("[kyty-image-trace] {}\n", text));
}

[[nodiscard]] const char* StageName(uint32_t stage) {
	switch (stage) {
		case 1: return "vertex";
		case 2: return "pixel";
		case 3: return "compute";
		case 4: return "mesh";
		default: return "other";
	}
}

struct PendingReadback {
	CaptureReadback::Ticket ticket;
	uint64_t                address = 0;
	uint64_t                size    = 0;
	uint64_t                shader  = 0;
	uint32_t                stage   = 0;
	uint64_t                serial  = 0;
	uint64_t                sequence = 0;
	ImageInfo               info {};
};

std::mutex                   g_mutex;
std::vector<PendingReadback> g_pending;
uint64_t                     g_written = 0;

constexpr size_t MaxPendingReadbacks = 64;

[[nodiscard]] uint32_t WordAt(const std::vector<uint8_t>& bytes, uint64_t offset) {
	uint32_t value = 0;
	if (offset + sizeof(value) <= bytes.size()) {
		std::memcpy(&value, bytes.data() + offset, sizeof(value));
	}
	return value;
}

// Summarize the z=0 plane of a tiled/layered image using the same block layout
// the renderer uploads and downloads.  A value that no correct producer can
// write (high16 > 11) is printed separately; this never substitutes a value for
// a byte the readback did not return.
void Summarize(const PendingReadback& pending, const CaptureReadback::Result& result,
               std::string& summary) {
	const auto& info = pending.info;
	if (info.extent.depth < 1 || info.extent.width == 0 || info.extent.height == 0 ||
	    info.bytes_per_block != 4 || result.bytes.empty()) {
		summary = "no z=0 summary (not a 32-bit volume)";
		return;
	}
	const auto base_offset = info.mip_layout[0].offset;
	uint32_t   sentinel    = 0;
	uint32_t   zero        = 0;
	uint32_t   invalid     = 0;
	uint32_t   max_high    = 0;
	uint32_t   max_word    = 0;
	uint32_t   max_x = 0, max_y = 0;
	uint32_t   present   = 0;
	uint32_t   absent    = 0;
	const bool tiled     = info.IsTiled();
	for (uint32_t y = 0; y < info.extent.height; y++) {
		for (uint32_t x = 0; x < info.extent.width; x++) {
			uint64_t offset = 0;
			if (tiled) {
				uint32_t block_offset = 0;
				if (!TileGetBlockOffset(info.tiling.block, x, y, 0, block_offset)) {
					++absent;
					continue;
				}
				offset = block_offset;
			} else {
				offset = (uint64_t {y} * info.extent.width + x) * 4u;
			}
			if (base_offset + offset + 4u > result.bytes.size()) {
				++absent;
				continue;
			}
			const auto word = WordAt(result.bytes, base_offset + offset);
			++present;
			if (word == 0xffffffffu) {
				++sentinel;
				continue;
			}
			if (word == 0) ++zero;
			const auto high = word >> 16u;
			if (high > 11u) ++invalid;
			if (high > max_high) {
				max_high = high;
				max_word = word;
				max_x    = x;
				max_y    = y;
			}
		}
	}
	summary = fmt::format(
	    "z=0 texels={} sentinel={} zero={} invalid(high16>11)={} max_high16={} at ({},{}) word=0x{:08x}"
	    "{}",
	    present, sentinel, zero, invalid, max_high, max_x, max_y, max_word,
	    absent != 0 ? fmt::format(" absent={}", absent) : std::string {});
}

} // namespace

namespace ImageTrace {

bool Enabled() {
	return Settings().enabled;
}

bool EnabledFor(uint64_t address, uint64_t size) {
	return Matches(address, size);
}

bool ReadbackEnabled() {
	return Settings().enabled && Settings().readback;
}

const char* Directory() {
	if (!Settings().enabled) return nullptr;
	return Settings().directory.c_str();
}

void NoteImageCreated(const Image& image) {
	if (!Matches(image.info.data.address, image.info.data.size)) return;
	Line(fmt::format(
	    "create image={} serial={} guest=0x{:016x}+0x{:x} vk={} extent={}x{}x{} format={} type={} "
	    "tile={} usage=0x{:x} flags=0x{:x} mips={} layers={} samples={} local={} recyclable={} "
	    "spilled={} recycled={} cpu_dirty={} gpu_modified={} metadata={}",
	    image.serial, image.serial, image.info.data.address, image.info.data.size,
	    reinterpret_cast<uintptr_t>(static_cast<VkImage>(image.backing.image)), image.backing.extent.width,
	    image.backing.extent.height, image.backing.extent.depth,
	    static_cast<int>(image.backing.format), static_cast<uint32_t>(image.info.type),
	    static_cast<uint32_t>(image.info.tile_mode),
	    static_cast<vk::ImageUsageFlags::MaskType>(image.backing.usage),
	    static_cast<vk::ImageCreateFlags::MaskType>(image.backing.flags),
	    image.backing.mip_levels, image.backing.layers, image.backing.samples,
	    image.backing.charge.local ? 1 : 0, image.backing.recyclable ? 1 : 0,
	    image.backing.spilled ? 1 : 0, image.backing.recycled ? 1 : 0,
	    image.IsCpuDirty() ? 1 : 0, image.IsGpuModified() ? 1 : 0,
	    static_cast<uint32_t>(image.info.metadata.kind)));
}

void NoteImageDestroyed(const Image& image) {
	if (!Matches(image.info.data.address, image.info.data.size)) return;
	Line(fmt::format("destroy image={} serial={} guest=0x{:016x}+0x{:x} vk={} uploads={} writes={} "
	                 "gpu_sequence={} cpu_dirty={} gpu_modified={}",
	                 image.serial, image.serial, image.info.data.address, image.info.data.size,
	                 reinterpret_cast<uintptr_t>(static_cast<VkImage>(image.backing.image)), image.uploads,
	                 image.write_count, image.gpu_write_sequence, image.IsCpuDirty() ? 1 : 0,
	                 image.IsGpuModified() ? 1 : 0));
}

void NoteImageResolved(const char* path, uint64_t address, uint64_t size, uint32_t image_index,
                       uint64_t serial, bool inserted, uint32_t binding_type, uint32_t overlaps,
                       const char* detail) {
	if (!Matches(address, size)) return;
	Line(fmt::format("resolve path={} image={} serial={} guest=0x{:016x}+0x{:x} inserted={} "
	                 "binding={} overlapping_images={} {}",
	                 path, image_index, serial, address, size, inserted ? 1 : 0, binding_type,
	                 overlaps, detail == nullptr ? "" : detail));
}

void NoteView(const Image& image, uint32_t view_type, int32_t format, uint32_t base_level,
              uint32_t level_count, uint32_t base_layer, uint32_t layer_count, bool storage,
              bool created) {
	if (!Matches(image.info.data.address, image.info.data.size)) return;
	Line(fmt::format("view image={} serial={} vk={} type={} format={} mip={}+{} layer={}+{} "
	                 "storage={} created={}",
	                 image.serial, image.serial, reinterpret_cast<uintptr_t>(static_cast<VkImage>(image.backing.image)),
	                 view_type, format, base_level, level_count, base_layer, layer_count,
	                 storage ? 1 : 0, created ? 1 : 0));
}

void NoteBarrier(const Image& image, bool emitted, uint32_t count, uint64_t src_stage,
                 uint64_t src_access, uint64_t dst_stage, uint64_t dst_access,
                 uint32_t old_layout, uint32_t new_layout) {
	if (!Matches(image.info.data.address, image.info.data.size)) return;
	Line(fmt::format("barrier image={} serial={} vk={} emitted={} count={} src_stage=0x{:x} "
	                 "src_access=0x{:x} dst_stage=0x{:x} dst_access=0x{:x} old_layout={} "
	                 "new_layout={}",
	                 image.serial, image.serial, reinterpret_cast<uintptr_t>(static_cast<VkImage>(image.backing.image)),
	                 emitted ? 1 : 0, count, src_stage, src_access, dst_stage, dst_access,
	                 old_layout, new_layout));
}

void NoteWriter(Image& image, uint64_t shader_hash, uint32_t stage, const char* kind) {
	if (!Matches(image.info.data.address, image.info.data.size)) return;
	image.trace_last_writer_hash  = shader_hash;
	image.trace_last_writer_stage = stage;
	Line(fmt::format("writer image={} serial={} kind={} shader=0x{:016x} stage={} sequence={} "
	                 "writes={}",
	                 image.serial, image.serial, kind == nullptr ? "" : kind, shader_hash, stage,
	                 image.gpu_write_sequence, image.write_count));
}

void NoteUpload(const Image& image, uint64_t bytes) {
	if (!Matches(image.info.data.address, image.info.data.size)) return;
	Line(fmt::format("upload image={} serial={} bytes=0x{:x} uploads={} writes={} gpu_sequence={} "
	                 "cpu_dirty={} gpu_modified={}",
	                 image.serial, image.serial, bytes, image.uploads, image.write_count,
	                 image.gpu_write_sequence, image.IsCpuDirty() ? 1 : 0,
	                 image.IsGpuModified() ? 1 : 0));
}

void NoteCpuInvalidate(const Image& image, uint64_t address, uint64_t size, bool partial) {
	if (!Matches(image.info.data.address, image.info.data.size)) return;
	Line(fmt::format("cpu_invalidate image={} serial={} guest=0x{:016x}+0x{:x} "
	                 "image_guest=0x{:016x}+0x{:x} partial={} gpu_modified={} safe_to_download={} "
	                 "writes={} uploads={}",
	                 image.serial, image.serial, address, size, image.info.data.address,
	                 image.info.data.size, partial ? 1 : 0, image.IsGpuModified() ? 1 : 0,
	                 image.SafeToDownload() ? 1 : 0, image.write_count, image.uploads));
}

void NoteBind(const Image& image, bool storage, uint64_t shader_hash, uint32_t stage,
              const char* binding_state, const char* first_state, const char* last_writer) {
	if (!Matches(image.info.data.address, image.info.data.size)) return;
	Line(fmt::format("bind image={} serial={} vk={} storage={} shader=0x{:016x} stage={} "
	                 "binding_state={} state={} last_writer={} gpu_sequence={} writes={} uploads={}",
	                 image.serial, image.serial, reinterpret_cast<uintptr_t>(static_cast<VkImage>(image.backing.image)),
	                 storage ? 1 : 0, shader_hash, StageName(stage),
	                 binding_state == nullptr ? "" : binding_state,
	                 first_state == nullptr ? "" : first_state,
	                 last_writer == nullptr ? "" : last_writer, image.gpu_write_sequence,
	                 image.write_count, image.uploads));
}

void MaybeRequestReadback(Image& image, CaptureReadback& capture, uint64_t shader_hash,
                          uint32_t stage) {
	if (!ReadbackEnabled() || !Matches(image.info.data.address, image.info.data.size)) return;
	if (!image.SafeToDownload()) {
		Line(fmt::format("readback_skip image={} serial={} guest=0x{:016x}+0x{:x} reason=not-settled "
		                 "cpu_dirty={} gpu_modified={} buffer_modified={}",
		                 image.serial, image.serial, image.info.data.address, image.info.data.size,
		                 image.IsCpuDirty() ? 1 : 0, image.IsGpuModified() ? 1 : 0,
		                 image.IsBufferModified() ? 1 : 0));
		return;
	}
	std::lock_guard lock {g_mutex};
	if (g_pending.size() >= MaxPendingReadbacks) return;
	for (const auto& pending: g_pending) {
		if (pending.address == image.info.data.address && pending.sequence == image.gpu_write_sequence &&
		    pending.serial == image.serial) {
			return;
		}
	}
	PendingReadback pending;
	pending.ticket   = capture.Request(image.info.data.address, image.info.data.size);
	pending.address  = image.info.data.address;
	pending.size     = image.info.data.size;
	pending.shader   = shader_hash;
	pending.stage    = stage;
	pending.serial   = image.serial;
	pending.sequence = image.gpu_write_sequence;
	pending.info     = image.info;
	g_pending.push_back(std::move(pending));
	Line(fmt::format("readback_request image={} serial={} guest=0x{:016x}+0x{:x} shader=0x{:016x} "
	                 "stage={} sequence={}",
	                 image.serial, image.serial, image.info.data.address, image.info.data.size,
	                 shader_hash, StageName(stage), image.gpu_write_sequence));
}

void DrainReadbacks(CaptureReadback& readback) {
	if (!ReadbackEnabled()) return;
	std::vector<PendingReadback> done;
	{
		std::lock_guard lock {g_mutex};
		if (g_pending.empty()) return;
		for (auto it = g_pending.begin(); it != g_pending.end();) {
			if (!it->ticket->Done() && !readback.Poll(it->ticket)) {
				++it;
				continue;
			}
			done.push_back(std::move(*it));
			it = g_pending.erase(it);
		}
	}
	if (done.empty()) return;
	std::error_code error;
	const std::string directory = Directory() == nullptr ? std::string {} : Directory();
	if (!directory.empty()) {
		std::filesystem::create_directories(directory, error);
	}
	std::ofstream manifest;
	if (!directory.empty()) {
		manifest.open(std::filesystem::path {directory} / "manifest.txt", std::ios::app);
	}
	for (auto& pending: done) {
		const auto& result  = *pending.ticket;
		std::string summary = "no bytes";
		if (result.Succeeded() && !result.bytes.empty()) {
			Summarize(pending, result, summary);
			if (!directory.empty()) {
				const auto name = fmt::format("consumer-{:05}-{:016x}.bin", ++g_written,
				                              pending.address);
				const auto path = std::filesystem::path {directory} / name;
				std::ofstream file(path, std::ios::binary);
				file.write(reinterpret_cast<const char*>(result.bytes.data()),
				           static_cast<std::streamsize>(result.bytes.size()));
				summary = fmt::format("file={} {}", name, summary);
			}
		} else {
			summary = fmt::format("status={} detail={}", CaptureReadback::StatusName(result.status),
			                      result.detail);
		}
		Line(fmt::format("readback_done guest=0x{:016x}+0x{:x} shader=0x{:016x} stage={} {}",
		                 pending.address, pending.size, pending.shader, StageName(pending.stage),
		                 summary));
		if (manifest.is_open()) {
			manifest << fmt::format("0x{:016x} 0x{:x} 0x{:016x} {} {}\n", pending.address,
			                        pending.size, pending.shader, StageName(pending.stage), summary);
		}
	}
}

} // namespace ImageTrace

} // namespace Libs::Graphics
