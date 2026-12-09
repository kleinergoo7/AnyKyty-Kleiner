#include "TestVulkanDevice.h"

#include "common/alignment.h"
#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/captureReadback.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "prx/libkernel/include/Api.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <thread>
#include <vector>

namespace Libs::Graphics {

struct CaptureReadbackTextureCacheTestAccess {
	static ImageId Create(TextureCache& cache, const ImageInfo& info) {
		Common::ScopedLock lock {cache.m_lock};
		return cache.InsertImage(info);
	}

	static void CommitGpuWrite(TextureCache& cache, ImageId id) {
		Common::ScopedLock lock {cache.m_lock};
		cache.CommitGpuWrite(cache.m_slot_images[id]);
	}
};

struct CaptureReadbackBufferCacheTestAccess {
	static void DiscardGpuWrites(BufferCache& cache, uint64_t address, uint64_t size) {
		cache.DiscardGpuWrites(address, size);
	}
};

}

namespace {

using namespace Libs::Graphics;

constexpr const char*  Name       = "kyty_shim_frame_capture_readback";
constexpr Prospero::TileMode VolumeTile = Prospero::TileMode::kStandard4KB;

void Require(bool condition, const std::string& what) {
	if (condition) {
		return;
	}
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, what.c_str());
	std::exit(1);
}

uint32_t Pattern(uint32_t x, uint32_t y, uint32_t z) {
	return 0x9e370000u ^ (z << 16u) ^ (y << 8u) ^ x;
}

void FillLinear(const ImageInfo& info, Buffer& upload) {
	auto       mapped = upload.Mapped();
	const auto copies = info.BufferCopies();
	for (const auto& copy: copies) {
		const uint32_t row_pixels = copy.bufferRowLength != 0 ? copy.bufferRowLength
		                                                      : copy.imageExtent.width;
		const uint32_t rows       = copy.bufferImageHeight != 0 ? copy.bufferImageHeight
		                                                        : copy.imageExtent.height;
		for (uint32_t slice = 0; slice < copy.imageExtent.depth; ++slice) {
			for (uint32_t y = 0; y < rows; ++y) {
				for (uint32_t x = 0; x < row_pixels; ++x) {
					uint32_t value = 0;
					if (x < copy.imageExtent.width && y < copy.imageExtent.height) {
						value = Pattern(x, y, static_cast<uint32_t>(copy.imageOffset.z) + slice);
					}
					const uint64_t offset =
					    copy.bufferOffset +
					    (uint64_t {slice} * rows + y) * row_pixels * sizeof(uint32_t) +
					    uint64_t {x} * sizeof(uint32_t);
					Require(offset + sizeof(value) <= mapped.size(),
					        "linear staging pattern exceeds the upload buffer");
					std::memcpy(mapped.data() + offset, &value, sizeof(value));
				}
			}
		}
	}
	upload.Flush(0, upload.Size());
}

std::vector<uint8_t> ExpectedTiled(const ImageInfo& info) {
	const auto& block = info.tiling.block;
	Require(block.family == TileBlockFamily::Standard4KB3D,
	        "the synthetic volume did not select the 4 KB 3-D tile family");
	Require(info.extent.width == block.block_width && info.extent.height == block.block_height &&
	            info.extent.depth == block.block_depth,
	        "the synthetic extent is not exactly one 4 KB 3-D tile block");
	Require(info.data.size == block.block_size, "the synthetic volume is not one tile block long");

	std::vector<uint8_t> expected(info.data.size, 0);
	for (uint32_t z = 0; z < info.extent.depth; ++z) {
		for (uint32_t y = 0; y < info.extent.height; ++y) {
			for (uint32_t x = 0; x < info.extent.width; ++x) {
				uint32_t offset = 0;
				Require(TileGetBlockOffset(block, x, y, z, offset),
				        "TileGetBlockOffset failed for the synthetic volume");
				const auto value = Pattern(x, y, z);
				Require(offset + sizeof(value) <= expected.size(),
				        "tiled offset exceeds the synthetic volume");
				std::memcpy(expected.data() + offset, &value, sizeof(value));
			}
		}
	}
	return expected;
}

std::vector<uint8_t> ExpectedTiled2D(const ImageInfo& info) {
	const auto& block = info.tiling.block;
	Require(block.family == TileBlockFamily::Standard4KB,
	        "the loading image did not select the 4 KB 2-D tile family");
	Require(info.mip_layout[0].pitch != 0, "the loading image has no tiled pitch");
	const uint32_t blocks_per_row =
	    (info.mip_layout[0].pitch + block.block_width - 1u) / block.block_width;
	std::vector<uint8_t> expected(info.data.size, 0);
	for (uint32_t y = 0; y < info.extent.height; ++y) {
		for (uint32_t x = 0; x < info.extent.width; ++x) {
			uint32_t inner = 0;
			Require(TileGetBlockOffset(block, x % block.block_width, y % block.block_height, 0, inner),
			        "TileGetBlockOffset failed for the loading image");
			const uint64_t block_index =
			    uint64_t {y / block.block_height} * blocks_per_row + x / block.block_width;
			const uint64_t offset = block_index * block.block_size + inner;
			Require(offset + sizeof(uint32_t) <= expected.size(),
			        "tiled offset exceeds the loading image");
			const auto value = Pattern(x, y, 0);
			std::memcpy(expected.data() + offset, &value, sizeof(value));
		}
	}
	return expected;
}

bool WaitForTicket(CaptureReadback& capture, const CaptureReadback::Ticket& ticket,
                   int timeout_ms) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	while (std::chrono::steady_clock::now() < deadline) {
		if (capture.Poll(ticket)) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::microseconds(250));
	}
	return capture.Poll(ticket);
}

int Run(GraphicContext& graphics) {
	constexpr uint64_t GuestBytes = 0xB00000;
	void*              guest      = nullptr;
	Require(sceKernelMapFlexibleMemory(&guest, GuestBytes, 0x03, 0) == 0 && guest != nullptr,
	        "could not map synthetic guest backing");
	const auto base = reinterpret_cast<uint64_t>(guest);
	std::memset(guest, 0, GuestBytes);

	struct GuestMapping {
		uint64_t address;
		~GuestMapping() { (void)sceKernelMunmap(address, GuestBytes); }
	} mapping {base};

	RenderContext renderer(graphics);
	CommandProcessor processor(renderer, 0);
	processor.Reset();
	auto& scheduler = renderer.GetCommandScheduler();
	scheduler.Begin(processor.GetCtx(), processor.GetUcfg(), processor.GetShCtx());

	ImageInfo info {};
	info.guest_format    = Prospero::BufferFormat::k32UInt;
	info.pixel_format    = vk::Format::eR32Uint;
	info.type            = Prospero::ImageType::kColor3D;
	info.tile_mode       = VolumeTile;
	info.extent          = {1, 1, 1};
	info.resources       = {1, 1};
	info.bytes_per_block = 4;
	info.samples         = 1;
	info.pitch           = 0;

	TileTextureBlockLayout probe {};
	Require(TileGetTextureBlockLayout(info.guest_format, VolumeTile, true, probe),
	        "could not query the 4 KB 3-D tile layout");
	info.extent = {probe.block.block_width, probe.block.block_height, probe.block.block_depth};
	info.UpdateSize();
	info.data = {base, info.data.size};
	Require(info.data.size != 0 && info.data.size <= CaptureReadback::MaxRequestBytes,
	        "synthetic image does not fit the capture slot");

	const auto image_id = CaptureReadbackTextureCacheTestAccess::Create(renderer.GetTextureCache(), info);
	Require(static_cast<bool>(image_id), "could not register the synthetic image");

	const auto linear_size = info.LinearSize();
	Buffer     upload(graphics, scheduler, MemoryUsage::Upload, 0,
	                  vk::BufferUsageFlagBits::eTransferSrc, linear_size,
	                  MemoryTelemetry::Kind::Upload);
	FillLinear(info, upload);

	auto& image = renderer.GetTextureCache().GetImage(image_id);
	image.Upload(info.BufferCopies(), upload.Handle(), 0, upload.Size());

	ImageInfo large_image {};
	large_image.guest_format    = Prospero::BufferFormat::k8_8_8_8UNorm;
	large_image.pixel_format    = vk::Format::eR8G8B8A8Unorm;
	large_image.type            = Prospero::ImageType::kColor2D;
	large_image.tile_mode       = Prospero::TileMode::kStandard4KB;
	large_image.extent          = {1920, 1080, 1};
	large_image.resources       = {1, 1};
	large_image.bytes_per_block = 4;
	large_image.samples         = 1;
	large_image.pitch           = 2048;
	large_image.UpdateSize();
	const auto large_addr = base + 0x10000;
	Require(large_image.data.size > (uint64_t {4} << 20u) &&
	            large_image.data.size <= CaptureReadback::MaxRequestBytes,
	        "synthetic loading image does not exercise the large bounded slot");
	large_image.data = {large_addr, large_image.data.size};

	const auto large_image_id =
	    CaptureReadbackTextureCacheTestAccess::Create(renderer.GetTextureCache(), large_image);
	Require(static_cast<bool>(large_image_id), "could not register the synthetic loading image");
	const auto large_linear_size = large_image.LinearSize();
	Buffer     large_upload(graphics, scheduler, MemoryUsage::Upload, 0,
	                        vk::BufferUsageFlagBits::eTransferSrc, large_linear_size,
	                        MemoryTelemetry::Kind::Upload);
	FillLinear(large_image, large_upload);
	auto& large_image_ref = renderer.GetTextureCache().GetImage(large_image_id);
	large_image_ref.Upload(large_image.BufferCopies(), large_upload.Handle(), 0,
	                       large_upload.Size());

	constexpr uint64_t BufferBytes = 0x4000;
	const auto         buffer_addr =
	    Common::AlignUp(large_addr + large_image.data.size + 0x1000, uint64_t {0x1000});
	Require(buffer_addr + BufferBytes <= base + GuestBytes,
	        "synthetic buffer range does not fit the guest mapping");

	Buffer buffer_upload(graphics, scheduler, MemoryUsage::Upload, 0,
	                     vk::BufferUsageFlagBits::eTransferSrc, BufferBytes,
	                     MemoryTelemetry::Kind::Upload);
	std::vector<uint32_t> buffer_expected(BufferBytes / sizeof(uint32_t));
	for (size_t i = 0; i < buffer_expected.size(); ++i) {
		buffer_expected[i] = 0x55aa0000u + static_cast<uint32_t>(i);
	}
	std::memcpy(buffer_upload.Mapped().data(), buffer_expected.data(), BufferBytes);
	buffer_upload.Flush(0, buffer_upload.Size());

	auto [buffer, buffer_offset] = renderer.GetBufferCache().ObtainRange(
	    buffer_addr, BufferBytes, true, false);
	Require(buffer != nullptr, "could not obtain the synthetic device-local buffer range");
	buffer->CopyFrom(scheduler.Current(), buffer_upload, 0, buffer_offset, BufferBytes);

	// Upload and buffer writes must complete before the capture is requested, so
	// the frame-point copy sees the bytes the guest would see.
	scheduler.Flush();
	scheduler.Finish();

	CaptureReadbackTextureCacheTestAccess::CommitGpuWrite(renderer.GetTextureCache(), image_id);
	CaptureReadbackTextureCacheTestAccess::CommitGpuWrite(renderer.GetTextureCache(), large_image_id);

	auto& capture = renderer.GetCaptureReadback();
	Require(capture.StagingBytes() == CaptureReadback::StagingPoolBytes,
	        "capture staging is not the bounded preallocated pool");

	auto image_ticket  = capture.Request(base, info.data.size);
	auto large_ticket  = capture.Request(large_addr, large_image.data.size);
	auto buffer_ticket = capture.Request(buffer_addr, BufferBytes);
	Require(image_ticket != nullptr && buffer_ticket != nullptr, "capture request was not queued");

	// The request only queued an address. This submission is the safe frame
	// point at which the renderer records the copies.
	scheduler.Flush();
	scheduler.Finish();

	Require(WaitForTicket(capture, image_ticket, 5000), "image capture did not complete");
	Require(WaitForTicket(capture, large_ticket, 5000), "large image capture did not complete");
	Require(WaitForTicket(capture, buffer_ticket, 5000), "buffer capture did not complete");

	Require(image_ticket->status == CaptureReadback::Status::Ready,
	        std::string("image capture failed: ") + image_ticket->detail);
	const auto expected = ExpectedTiled(info);
	Require(image_ticket->bytes.size() == expected.size(),
	        "image capture returned the wrong byte count");
	Require(std::memcmp(image_ticket->bytes.data(), expected.data(), expected.size()) == 0,
	        "image capture did not return guest (4 KB 3-D tiled) layout bytes");

	Require(large_ticket->status == CaptureReadback::Status::Ready,
	        std::string("large image capture failed: ") + large_ticket->detail);
	const auto large_expected = ExpectedTiled2D(large_image);
	Require(large_ticket->bytes.size() == large_expected.size(),
	        "large image capture returned the wrong byte count");
	Require(std::memcmp(large_ticket->bytes.data(), large_expected.data(),
	                    large_expected.size()) == 0,
	        "large image capture did not return guest 4 KB 2-D tiled layout bytes");

	// The frame recorder asks for 4 MiB chunks.  The slot decision must use the
	// whole image footprint and the chunk must be sliced from the full copy.
	constexpr uint64_t Chunk = uint64_t {4} << 20u;
	auto large_chunk = capture.Request(large_addr, Chunk);
	scheduler.Flush();
	scheduler.Finish();
	Require(WaitForTicket(capture, large_chunk, 5000), "large chunk capture did not complete");
	Require(large_chunk->status == CaptureReadback::Status::Ready,
	        std::string("large chunk capture failed: ") + large_chunk->detail);
	Require(large_chunk->bytes.size() == Chunk, "large chunk capture returned the wrong size");
	Require(std::memcmp(large_chunk->bytes.data(), large_expected.data(), Chunk) == 0,
	        "large chunk capture did not return the first guest-layout slice");

	Require(buffer_ticket->status == CaptureReadback::Status::Ready,
	        std::string("buffer capture failed: ") + buffer_ticket->detail);
	Require(buffer_ticket->bytes.size() == BufferBytes,
	        "buffer capture returned the wrong byte count");
	Require(std::memcmp(buffer_ticket->bytes.data(), buffer_expected.data(), BufferBytes) == 0,
	        "buffer capture did not return the device-local buffer bytes");

	// A range that no renderer resource covers must be reported, never zeroed.
	auto missing = capture.Request(base + GuestBytes - 0x1000, 0x1000);
	scheduler.Flush();
	scheduler.Finish();
	Require(WaitForTicket(capture, missing, 5000), "missing-range capture did not complete");
	Require(missing->status == CaptureReadback::Status::Missing,
	        "unbacked range was not reported missing");

	Require(capture.StagingBytes() <= CaptureReadback::StagingPoolBytes,
	        "capture staging memory exceeded its bound");
	CaptureReadbackBufferCacheTestAccess::DiscardGpuWrites(renderer.GetBufferCache(),
	                                                       buffer_addr, BufferBytes);
	std::printf("%s: loading footprint=0x%llx pool=0x%llx large_slot=0x%llx\n", Name,
	            static_cast<unsigned long long>(large_image.data.size),
	            static_cast<unsigned long long>(CaptureReadback::StagingPoolBytes),
	            static_cast<unsigned long long>(CaptureReadback::LargeSlotBytes));
	std::printf("%s: ok\n", Name);
	return 0;
}

}

extern "C" int RunKytyFrameCaptureReadbackTest() {
	Common::InitializeThreads();
	Config::Initialize();
	Config::Load(Config::ConfigOptions {});
	KytyShimTests::TestVulkanDevice gpu;
	if (const auto* unavailable = gpu.Initialize(false, true)) {
		const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
		std::fprintf(stderr, "%s: %s, no usable Vulkan device (%s)\n", Name,
		             required ? "FAILED" : "skipped", unavailable);
		return required ? 1 : 77;
	}
	if (!gpu.graphics.CreateAllocator()) {
		std::fprintf(stderr, "%s: FAILED: could not create the Vulkan allocator\n", Name);
		return 1;
	}
	try {
		return Run(gpu.graphics);
	} catch (const std::exception& error) {
		std::fprintf(stderr, "%s: FAILED: %s\n", Name, error.what());
		return 1;
	}
}
