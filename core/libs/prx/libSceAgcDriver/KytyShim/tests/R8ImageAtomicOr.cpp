#include "TestVulkanDevice.h"
#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/image/tiler.h"
#include "graphics/shader/shader.h"
#include "kernel/memory.h"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#include "prx/libkernel/include/Api.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace Libs::Graphics {

struct BufferCacheTestAccess {
	static void DiscardGpuWrites(BufferCache& cache, uint64_t address, uint64_t size) {
		cache.DiscardGpuWrites(address, size);
	}
};

struct TextureCacheTestAccess {
	static ImageId Create(TextureCache& cache, const ImageInfo& info) {
		Common::ScopedLock lock {cache.m_lock};
		return cache.InsertImage(info);
	}

	static void ClearLayers(TextureCache& cache, CommandBuffer& command, ImageId image,
	                        uint32_t first, uint32_t count, uint32_t value) {
		const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eColor, 0, 1, first, count};
		const vk::ClearValue clear {.color = {.uint32 = {std::array<uint32_t, 4> {value, 0, 0, 0}}}};
		cache.ClearImage(command, image, vk::Format::eR32Uint, range, clear);
	}

	static bool QueueDownload(TextureCache& cache, ImageId image) {
		Common::ScopedLock lock {cache.m_lock};
		return cache.DownloadImageMemory(image);
	}

	static void Copy(TextureCache& cache, ImageId destination, ImageId source) {
		Common::ScopedLock lock {cache.m_lock};
		cache.CopyImage(destination, source);
	}

	static void Upload(TextureCache& cache, ImageId image, Buffer& source, uint64_t offset) {
		Common::ScopedLock lock {cache.m_lock};
		cache.UploadImage(cache.m_slot_images[image], source, offset);
	}

	static void Download(TextureCache& cache, ImageId image, Buffer& destination, uint64_t offset,
	                     uint64_t size) {
		Common::ScopedLock lock {cache.m_lock};
		cache.DownloadImage(cache.m_slot_images[image], destination, offset, size, 1);
	}

	static void CommitGpuWrite(TextureCache& cache, ImageId image) {
		Common::ScopedLock lock {cache.m_lock};
		cache.CommitGpuWrite(cache.m_slot_images[image]);
	}

	static bool Watched(TextureCache& cache, uint64_t address) {
		return cache.m_page_manager.IsWatched(address);
	}

	static std::array<bool, 2> ApplyPendingClears(TextureCache& cache, const ImageInfo& info) {
		Common::ScopedLock         lock {cache.m_lock};
		TextureCache::MetaDataInfo meta {};
		cache.ApplyPendingMetaClears(info, meta);
		return {meta.clear_mask.test(0), meta.clear_mask.test(1)};
	}
};

}

namespace {

using namespace Libs::Graphics;

constexpr uint64_t Page = 0x10000;
constexpr uint64_t GuestBytes = 11 * Page;
constexpr uint64_t DccBytes = 0x1000;
constexpr uint32_t Width = 256;
constexpr uint32_t Height = 256;
constexpr uint32_t Format8UInt = 5;
constexpr uint32_t Format32UInt = 20;
constexpr uint32_t DispatchMode = 0x41;
constexpr uint32_t LaterBufferValue = 0x6b6b6b6b;
constexpr std::array<uint8_t, 4> InitialPixels {0x31, 0x10, 0x20, 0x52};
constexpr std::array<uint8_t, 4> UpdatedPixels {0x31, 0x14, 0x28, 0x52};
constexpr std::array<uint32_t, 21> AtomicShader {
	0x7e0002ffu, 1u,
	0x7e020280u,
	0x7e0402ffu, 0x104u,
	0xf0642108u, 0x00000200u,
	0xbf8c3f70u,
	0xe0700000u, 0x80020200u,
	0x7e0002ffu, 2u,
	0x7e0402ffu, 0x208u,
	0xf0642108u, 0x00000200u,
	0xbf8c3f70u,
	0xe0700004u, 0x80020200u,
	0xbf8c3f70u,
	0xbf810000u,
};

struct GpuWritesCleanup {
	BufferCache& cache;
	uint64_t image_a;
	uint64_t image_b;
	uint64_t image_c;
	uint64_t image_d;
	uint64_t output;
	uint64_t metadata;
	~GpuWritesCleanup() {
		BufferCacheTestAccess::DiscardGpuWrites(cache, image_a, Page);
		BufferCacheTestAccess::DiscardGpuWrites(cache, image_b, Page);
		BufferCacheTestAccess::DiscardGpuWrites(cache, image_c, Page);
		BufferCacheTestAccess::DiscardGpuWrites(cache, image_d, Page);
		BufferCacheTestAccess::DiscardGpuWrites(cache, output, Page);
		BufferCacheTestAccess::DiscardGpuWrites(cache, metadata, Page);
	}
};

void Require(bool passed, const char* description) {
	if (!passed) throw std::runtime_error(description);
}

void WaitForTick(CommandScheduler& scheduler, uint64_t tick) {
	auto& master = scheduler.GetMasterSemaphore();
	const auto semaphore = master.Handle();
	const vk::SemaphoreWaitInfo info {
		.semaphoreCount = 1, .pSemaphores = &semaphore, .pValues = &tick};
	Require(scheduler.Graphics().device.waitSemaphores(info, 5'000'000'000) == vk::Result::eSuccess,
	        "GPU dispatch did not finish");
	master.Refresh();
	scheduler.WaitPriorityOperations(tick);
}

void Complete(CommandScheduler& scheduler) {
	const auto tick = scheduler.CurrentTick();
	scheduler.Flush();
	WaitForTick(scheduler, tick);
}

ImageInfo ImageDescription(uint64_t address, vk::Format format) {
	ImageInfo info;
	info.data.address = address;
	info.pixel_format = format;
	info.guest_format = Prospero::BufferFormat::k8UInt;
	info.extent = vk::Extent3D {Width, Height, 1};
	info.bytes_per_block = 1;
	info.tile_mode = Prospero::TileMode::kRenderTarget;
	info.UpdateSize();
	Require(info.data.size == Page, "the R8 render-target fixture is not one 64KB tile");
	return info;
}

ImageInfo DccImageDescription(uint64_t address, vk::Format format, uint64_t metadata) {
	auto info = ImageDescription(address, format);
	TileSizeAlign size {};
	Require(TileGetDccSize(Width, Height, 1, 1, 1, info.tile_mode, size) &&
	        size.size == DccBytes, "the R8 DCC fixture has an unexpected metadata size");
	info.metadata.kind = ImageMetadataKind::Dcc;
	info.metadata.range = {metadata, size.size};
	info.metadata.dcc_alpha_msb = false;
	return info;
}

void SetMetadata(uint64_t address, uint8_t value) {
	std::array<uint8_t, DccBytes> bytes {};
	bytes.fill(value);
	Require(Libs::LibKernel::Memory::TryWriteBacking(address, bytes.data(), bytes.size()),
	        "could not initialize the R8 DCC metadata");
}

void CheckMetadata(uint64_t address, uint8_t value) {
	std::array<uint8_t, DccBytes> bytes {};
	Require(Libs::LibKernel::Memory::TryReadBacking(address, bytes.data(), bytes.size()) &&
	        std::all_of(bytes.begin(), bytes.end(), [value](uint8_t byte) { return byte == value; }),
	        "the R8 DCC metadata did not hold the expected code");
}

void InitializeImage(uint64_t address) {
	const auto info = ImageDescription(address, vk::Format::eR8Uint);
	const auto& block = info.tiling.block;
	std::array<uint8_t, Page> initial {};
	for (uint32_t x = 0; x < InitialPixels.size(); ++x) {
		uint32_t offset = 0;
		Require(TileGetBlockOffset(block, x, 0, 0, offset) && offset == x,
		        "the selected R8 pixels do not occupy adjacent guest bytes");
		initial[offset] = InitialPixels[x];
	}
	Require(Libs::LibKernel::Memory::TryWriteBacking(address, initial.data(), initial.size()),
	        "could not initialize the R8 guest tile");
}

void Dispatch(CommandProcessor& processor, uint64_t code, uint64_t image, uint64_t output,
              uint64_t metadata = 0) {
	constexpr uint32_t BufferControl = (0x01016facu & ~(0x7fu << 12u)) |
	                                   (Format32UInt << 12u) | (3u << 28u);
	const uint32_t width_minus_one = Width - 1;
	Require((metadata & 0xffu) == 0, "the R8 DCC metadata address is not aligned");
	const auto meta_field = metadata >> 8u;
	const auto meta_flags = metadata == 0 ? 0u : 3u << 20u;
	std::vector<uint32_t> commands {
		KYTY_PM4(4, Pm4::IT_SET_SH_REG, 0), 0x20c, static_cast<uint32_t>(code >> 8u),
		static_cast<uint32_t>(code >> 40u),
		KYTY_PM4(3, Pm4::IT_SET_SH_REG, 0), 0x212, 0,
		KYTY_PM4(3, Pm4::IT_SET_SH_REG, 0), 0x213, 12u << 1u,
		KYTY_PM4(5, Pm4::IT_SET_SH_REG, 0), 0x207, 1, 1, 1,
		KYTY_PM4(14, Pm4::IT_SET_SH_REG, 0), 0x240,
		static_cast<uint32_t>(image >> 8u),
		static_cast<uint32_t>(image >> 40u) | (Format8UInt << 20u) |
		    ((width_minus_one & 3u) << 30u),
		(width_minus_one >> 2u) | ((Height - 1u) << 14u),
		(static_cast<uint32_t>(Prospero::ImageType::kColor2D) << 28u) |
		    (static_cast<uint32_t>(Prospero::TileMode::kRenderTarget) << 20u) |
		    DstSel(4, 5, 6, 7),
		0, 0, static_cast<uint32_t>((meta_field & 0xffu) << 24u) | meta_flags,
		static_cast<uint32_t>(meta_field >> 8u),
		static_cast<uint32_t>(output), static_cast<uint32_t>((output >> 32u) & 0xffffu),
		2 * sizeof(uint32_t), BufferControl,
		KYTY_PM4(5, Pm4::IT_DISPATCH_DIRECT, 0), 1, 1, 1, DispatchMode,
	};
	Pm4Execution execution;
	Require(processor.Process(execution, commands) == Pm4ProcessResult::Complete,
	        "the R8 image atomic dispatch did not finish recording");
}

template <typename T>
std::array<T, 4> ReadPixels(GraphicContext& graphics, CommandScheduler& scheduler, Image& image) {
	constexpr uint64_t Bytes = 4 * sizeof(T);
	Buffer readback(graphics, scheduler, MemoryUsage::Download, 0,
	                vk::BufferUsageFlagBits::eTransferDst, Bytes);
	const std::array copies {vk::BufferImageCopy {
	    0, 0, 0, {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, {}, {4, 1, 1}}};
	image.Download(copies, readback.Handle(), 0, Bytes);
	Complete(scheduler);
	readback.Invalidate(0, Bytes);
	std::array<T, 4> pixels {};
	std::memcpy(pixels.data(), readback.Mapped().data(), Bytes);
	return pixels;
}

void CheckAtomicResult(GraphicContext& graphics, RenderContext& renderer, uint64_t image_address,
	                   uint64_t output_address, bool sampled_alias) {
	auto& scheduler = renderer.GetCommandScheduler();
	auto& buffers = renderer.GetBufferCache();
	auto& textures = renderer.GetTextureCache();
	std::array<uint32_t, 2> old_values {};
	buffers.ReadMemory(output_address, sizeof(old_values));
	Require(Libs::LibKernel::Memory::TryReadBacking(output_address, old_values.data(),
	                                                sizeof(old_values)),
	        "could not read the image atomic return values");
	Require(old_values == std::array<uint32_t, 2> {InitialPixels[1], InitialPixels[2]},
	        "the R8 image atomics returned the wrong old values");
	const auto expected = ImageDescription(image_address, vk::Format::eR32Uint);
	const auto id = textures.FindImageFromRange(image_address, expected.data.size);
	Require(static_cast<bool>(id), "the atomic image was not registered");
	auto& image = textures.GetImage(id);
	Require(image.info.pixel_format == vk::Format::eR32Uint &&
	        image.info.guest_format == Prospero::BufferFormat::k8UInt &&
	        image.info.data.size == Page, "the R8 atomic image was not promoted with its guest layout");
	const auto pixels = ReadPixels<uint32_t>(graphics, scheduler, image);
	for (uint32_t x = 0; x < UpdatedPixels.size(); ++x) {
		Require(pixels[x] == UpdatedPixels[x],
		        "the promoted image lost an atomic update or changed an adjacent pixel");
	}
	if (sampled_alias) {
		TextureCache::ImageDesc alias {.info = ImageDescription(image_address, vk::Format::eR8Uint)};
		alias.view_info.format = vk::Format::eR8Uint;
		const auto alias_id = textures.FindImage(alias, true);
		Require(static_cast<bool>(alias_id) && alias_id != id,
		        "the R8 sampled alias did not acquire its own compatible image");
		Require(static_cast<bool>(textures.FindTexture(alias_id, alias)),
		        "could not acquire the R8 sampled alias view");
		const auto alias_pixels = ReadPixels<uint8_t>(graphics, scheduler, textures.GetImage(alias_id));
		Require(alias_pixels == UpdatedPixels,
		        "the R8 sampled alias did not see both atomic updates and untouched neighbors");
		return;
	}
	const auto tick = scheduler.CurrentTick();
	Require(TextureCacheTestAccess::QueueDownload(textures, id) &&
	        textures.WriteBackTick(image_address + 4, sizeof(uint32_t)) == tick,
	        "the promoted atomic image write-back was not pending");
	(void)buffers.ObtainRange(image_address + 4, sizeof(uint32_t), true, false);
	buffers.FillBuffer(image_address + 4, sizeof(uint32_t), LaterBufferValue, false);
	Require(scheduler.CurrentTick() == tick,
	        "the image write-back and newer buffer write did not share a tick");
	const auto [buffer, offset] = buffers.ObtainRange(image_address + 4, sizeof(uint32_t), false, false);
	Buffer newer(graphics, scheduler, MemoryUsage::Download, 0,
	             vk::BufferUsageFlagBits::eTransferDst, sizeof(uint32_t));
	newer.CopyFrom(scheduler.Current(), *buffer, offset, 0, sizeof(uint32_t));
	const auto last = scheduler.CurrentTick();
	scheduler.Wait(last);
	scheduler.WaitPriorityOperations(last);
	newer.Invalidate(0, sizeof(uint32_t));
	uint32_t visible = 0;
	std::memcpy(&visible, newer.Mapped().data(), sizeof(visible));
	Require(visible == LaterBufferValue,
	        "the newer GPU buffer write did not remain visible");
	std::array<uint8_t, Page> backing {};
	Require(Libs::LibKernel::Memory::TryReadBacking(image_address, backing.data(), backing.size()),
	        "could not read the guest tile after image write-back");
	for (uint32_t x = 0; x < UpdatedPixels.size(); ++x) {
		Require(backing[x] == UpdatedPixels[x],
		        "the promoted image write-back lost an updated byte or untouched neighbor");
	}
	for (uint32_t x = 4; x < 8; ++x) {
		Require(backing[x] == 0,
		        "the older image write-back published over the newer GPU buffer range");
	}
	Require(textures.WriteBackTick(image_address + 4, sizeof(uint32_t)) == 0,
	        "the promoted image write-back remained pending");
}

void CheckCompressedAtomicResult(GraphicContext& graphics, RenderContext& renderer,
                                 uint64_t image_address, uint64_t metadata_address,
                                 uint64_t output_address,
                                 std::array<uint32_t, 2> expected_old,
                                 std::array<uint8_t, 4> expected_pixels) {
	auto& scheduler = renderer.GetCommandScheduler();
	auto& buffers = renderer.GetBufferCache();
	auto& textures = renderer.GetTextureCache();
	std::array<uint32_t, 2> old_values {};
	buffers.ReadMemory(output_address, sizeof(old_values));
	Require(Libs::LibKernel::Memory::TryReadBacking(output_address, old_values.data(),
	                                                sizeof(old_values)) &&
	        old_values == expected_old, "the compressed R8 atomics returned wrong old values");
	const auto id = textures.FindImageFromRange(image_address, Page);
	Require(static_cast<bool>(id), "the compressed R8 atomic image was not registered");
	auto& image = textures.GetImage(id);
	Require(image.info.pixel_format == vk::Format::eR32Uint &&
	        image.info.metadata.kind == ImageMetadataKind::Dcc &&
	        image.info.metadata.range == GuestRange {metadata_address, DccBytes},
	        "the compressed R8 atomic image lost its guest metadata layout");
	const auto pixels = ReadPixels<uint32_t>(graphics, scheduler, image);
	for (uint32_t x = 0; x < expected_pixels.size(); ++x) {
		Require(pixels[x] == expected_pixels[x],
		        "the compressed R8 image lost an atomic update or an untouched pixel");
	}
	CheckMetadata(metadata_address, 0xff);
	TextureCache::ImageDesc alias {
	    .info = DccImageDescription(image_address, vk::Format::eR8Uint, metadata_address)};
	alias.view_info.format = vk::Format::eR8Uint;
	const auto alias_id = textures.FindImage(alias, true);
	Require(static_cast<bool>(alias_id) && alias_id != id &&
	        static_cast<bool>(textures.FindTexture(alias_id, alias)),
	        "the compressed R8 sampled alias was not acquired");
	const auto alias_pixels = ReadPixels<uint8_t>(graphics, scheduler, textures.GetImage(alias_id));
	Require(alias_pixels == expected_pixels,
	        "the compressed R8 sampled alias lost the atomic result");
}

void CheckForeignViewRoundTrip(GraphicContext& graphics, RenderContext& renderer, CommandProcessor& processor,
                               uint64_t code, uint64_t image_address, uint64_t output_address) {
	auto& scheduler = renderer.GetCommandScheduler();
	auto& buffers = renderer.GetBufferCache();
	auto& textures = renderer.GetTextureCache();
	const auto promoted_id = textures.FindImageFromRange(image_address, Page);
	Require(static_cast<bool>(promoted_id) && IsPromotedR8(textures.GetImage(promoted_id).info),
	        "the foreign-view fixture does not start from a promoted R8 image");
	TextureCache::ImageDesc unorm {.info = ImageDescription(image_address, vk::Format::eR8Unorm)};
	unorm.info.guest_format = Prospero::BufferFormat::k8UNorm;
	unorm.view_info.format = vk::Format::eR8Unorm;
	ImageId unorm_id;
	{
		const Common::SoftExitScope soft;
		try {
			unorm_id = textures.FindImage(unorm, true);
		} catch (const Common::SoftExitError&) {
			Require(false, "an R8_UNORM view over a promoted R8 image exits");
		}
	}
	Require(static_cast<bool>(unorm_id) && unorm_id != promoted_id &&
	        textures.GetImage(unorm_id).info.pixel_format == vk::Format::eR8Unorm &&
	        static_cast<bool>(textures.FindTexture(unorm_id, unorm)),
	        "the R8_UNORM view over a promoted R8 image did not get its own image");
	Require(textures.FindImageFromRange(image_address, Page, false) == unorm_id,
	        "the promoted R8 image still holds the bytes of the R8_UNORM view");
	const auto unorm_pixels = ReadPixels<uint8_t>(graphics, scheduler, textures.GetImage(unorm_id));
	Require(unorm_pixels == UpdatedPixels,
	        "the R8_UNORM view did not see the atomic result written back by the promoted image");
	Dispatch(processor, code, image_address, output_address);
	Complete(scheduler);
	std::array<uint32_t, 2> old_values {};
	buffers.ReadMemory(output_address, sizeof(old_values));
	Require(Libs::LibKernel::Memory::TryReadBacking(output_address, old_values.data(), sizeof(old_values)) &&
	            old_values == std::array<uint32_t, 2> {UpdatedPixels[1], UpdatedPixels[2]},
	        "the atomics after an R8_UNORM view did not read the texels it held");
	const auto again_id = textures.FindImageFromRange(image_address, Page);
	Require(static_cast<bool>(again_id) && IsPromotedR8(textures.GetImage(again_id).info),
	        "the atomic bind after an R8_UNORM view did not promote the image again");
	const auto pixels = ReadPixels<uint32_t>(graphics, scheduler, textures.GetImage(again_id));
	for (uint32_t x = 0; x < UpdatedPixels.size(); ++x) {
		Require(pixels[x] == UpdatedPixels[x], "the atomics after an R8_UNORM view changed a texel");
	}
}

void CheckOddByteConversion(GraphicContext& graphics, RenderContext& renderer) {
	auto& scheduler = renderer.GetCommandScheduler();
	auto& buffers = renderer.GetBufferCache();
	constexpr std::array<std::array<uint8_t, 5>, 2> Pixels {{
	    {0x11, 0x32, 0x53, 0x74, 0x95},
	    {0xa6, 0x87, 0x68, 0x49, 0x2a},
	}};
	std::array<uint8_t, 64> source_bytes {};
	source_bytes.fill(0xa5);
	for (uint32_t y = 0; y < Pixels.size(); ++y) {
		for (uint32_t x = 0; x < Pixels[y].size(); ++x) {
			source_bytes[1 + 7 * y + x] = Pixels[y][x];
		}
	}
	const auto usage = vk::BufferUsageFlagBits::eStorageBuffer;
	Buffer source(graphics, scheduler, MemoryUsage::Upload, 0, usage, source_bytes.size());
	Buffer promoted(graphics, scheduler, MemoryUsage::Download, 0, usage, source_bytes.size());
	Buffer demoted(graphics, scheduler, MemoryUsage::Download, 0, usage, source_bytes.size());
	std::memcpy(source.Mapped().data(), source_bytes.data(), source_bytes.size());
	std::memset(promoted.Mapped().data(), 0xcd, source_bytes.size());
	std::memset(demoted.Mapped().data(), 0xd7, source_bytes.size());
	source.Flush(0, source_bytes.size());
	promoted.Flush(0, source_bytes.size());
	demoted.Flush(0, source_bytes.size());
	TileManager tiler(graphics, scheduler, buffers.GetUtilityBuffer(MemoryUsage::Stream));
	TileManager::D16Layout promote_layout {
	    .width = 5, .height = 2, .layers = 1,
	    .source_row_stride = 7, .target_row_stride = 24,
	    .source_slice_stride = 14, .target_slice_stride = 48};
	tiler.ConvertR8({source.Handle(), 1, 63}, {promoted.Handle(), 4, 60},
	                TileManager::R8Direction::Promote, promote_layout);
	Complete(scheduler);
	promoted.Invalidate(0, source_bytes.size());
	for (uint32_t y = 0; y < Pixels.size(); ++y) {
		for (uint32_t x = 0; x < Pixels[y].size(); ++x) {
			uint32_t value = 0;
			std::memcpy(&value, promoted.Mapped().data() + 4 + 24 * y + 4 * x, sizeof(value));
			Require(value == Pixels[y][x], "odd-offset R8 promotion returned the wrong pixel");
		}
	}
	TileManager::D16Layout demote_layout {
	    .width = 5, .height = 2, .layers = 1,
	    .source_row_stride = 24, .target_row_stride = 7,
	    .source_slice_stride = 48, .target_slice_stride = 14};
	tiler.ConvertR8({promoted.Handle(), 4, 60}, {demoted.Handle(), 3, 61},
	                TileManager::R8Direction::Demote, demote_layout);
	Complete(scheduler);
	demoted.Invalidate(0, source_bytes.size());
	for (uint32_t i = 0; i < source_bytes.size(); ++i) {
		uint8_t expected = 0xd7;
		for (uint32_t y = 0; y < Pixels.size(); ++y) {
			if (i >= 3 + 7 * y && i < 3 + 7 * y + Pixels[y].size()) {
				expected = Pixels[y][i - 3 - 7 * y];
			}
		}
		Require(demoted.Mapped()[i] == expected,
		        "odd-offset R8 demotion changed an updated pixel or an untouched byte");
	}
}

void CheckLinearExactEnd(GraphicContext& graphics, RenderContext& renderer, uint64_t address) {
	auto& scheduler = renderer.GetCommandScheduler();
	auto& textures = renderer.GetTextureCache();
	ImageInfo info;
	info.data.address = address;
	info.pixel_format = vk::Format::eR32Uint;
	info.guest_format = Prospero::BufferFormat::k8UInt;
	info.extent = vk::Extent3D {Width, 1, 1};
	info.UpdateSize();
	Require(!info.IsTiled() && info.data.size == Width && info.LinearSize() == Width,
	        "the linear R8 fixture does not end at the last active pixel");
	const auto id = TextureCacheTestAccess::Create(textures, info);
	constexpr uint64_t BufferBytes = Width + 1;
	const auto usage = vk::BufferUsageFlagBits::eStorageBuffer |
	                   vk::BufferUsageFlagBits::eTransferSrc |
	                   vk::BufferUsageFlagBits::eTransferDst;
	Buffer source(graphics, scheduler, MemoryUsage::Upload, 0, usage, BufferBytes);
	Buffer destination(graphics, scheduler, MemoryUsage::Download, 0, usage, BufferBytes);
	std::array<uint8_t, BufferBytes> expected {};
	expected[0] = 0xb7;
	for (uint32_t x = 0; x < Width; ++x) {
		expected[x + 1] = static_cast<uint8_t>(0x5a + 37 * x);
	}
	std::memcpy(source.Mapped().data(), expected.data(), expected.size());
	std::memset(destination.Mapped().data(), 0x9c, BufferBytes);
	source.Flush(0, BufferBytes);
	destination.Flush(0, BufferBytes);
	TextureCacheTestAccess::Upload(textures, id, source, 1);
	Buffer native(graphics, scheduler, MemoryUsage::Download, 0,
	              vk::BufferUsageFlagBits::eTransferDst, Width * sizeof(uint32_t));
	const std::array copies {vk::BufferImageCopy {
	    0, 0, 0, {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, {}, {Width, 1, 1}}};
	textures.GetImage(id).Download(copies, native.Handle(), 0, native.Size());
	Complete(scheduler);
	native.Invalidate(0, native.Size());
	for (uint32_t x = 0; x < Width; ++x) {
		uint32_t pixel = 0;
		std::memcpy(&pixel, native.Mapped().data() + x * sizeof(pixel), sizeof(pixel));
		Require(pixel == expected[x + 1], "linear R8 upload lost a pixel at the exact buffer end");
	}
	TextureCacheTestAccess::Download(textures, id, destination, 1, Width);
	Complete(scheduler);
	destination.Invalidate(0, BufferBytes);
	Require(destination.Mapped()[0] == 0x9c,
	        "linear R8 download changed the byte before its destination offset");
	for (uint32_t x = 0; x < Width; ++x) {
		Require(destination.Mapped()[x + 1] == expected[x + 1],
		        "linear R8 download lost a pixel at the exact buffer end");
	}
}

void Probe(GraphicContext& graphics) {
	void* guest = nullptr;
	Require(sceKernelMapFlexibleMemory(&guest, GuestBytes, 0x03, 0) == 0 && guest != nullptr,
	        "could not map synthetic guest memory");
	const auto code = reinterpret_cast<uint64_t>(guest);
	const auto image_a = (code + 2 * Page - 1) & ~(Page - 1);
	const auto image_b = image_a + Page;
	const auto image_c = image_b + Page;
	const auto image_d = image_c + Page;
	const auto image_e = image_d + Page;
	const auto output = image_e + Page;
	const auto metadata_c = output + Page;
	const auto metadata_d = metadata_c + DccBytes;
	const auto metadata_e = metadata_d + DccBytes;
	Require(metadata_e + DccBytes <= code + GuestBytes,
	        "the synthetic guest mapping is too small");
	std::memcpy(reinterpret_cast<void*>(code), AtomicShader.data(), AtomicShader.size() * sizeof(uint32_t));
	ShaderMapUserData(code, {.type = Prospero::ShaderBinaryType::kCs,
	                         .code_size_bytes = static_cast<uint32_t>(AtomicShader.size() * sizeof(uint32_t))});
	InitializeImage(image_a);
	InitializeImage(image_b);
	InitializeImage(image_c);
	InitializeImage(image_d);
	InitializeImage(image_e);
	SetMetadata(metadata_c, 0xff);
	SetMetadata(metadata_d, 0xff);
	SetMetadata(metadata_e, 0x00);
	{
		RenderContext renderer(graphics);
		renderer.InitializeGpu(nullptr);
		CommandProcessor processor(renderer, 0);
		processor.Reset();
		auto& scheduler = renderer.GetCommandScheduler();
		scheduler.Begin(processor.GetCtx(), processor.GetUcfg(), processor.GetShCtx());
		GpuWritesCleanup cleanup {renderer.GetBufferCache(), image_a, image_b,
		                         image_c, image_d, output, metadata_c};
		Dispatch(processor, code, image_a, output);
		Complete(scheduler);
		CheckAtomicResult(graphics, renderer, image_a, output, true);
		TextureCache::ImageDesc seed {.info = ImageDescription(image_b, vk::Format::eR8Uint)};
		seed.view_info.format = vk::Format::eR8Uint;
		auto& textures = renderer.GetTextureCache();
		const auto seed_id = textures.FindImage(seed, true);
		Require(static_cast<bool>(seed_id) &&
		        textures.GetImage(seed_id).info.pixel_format == vk::Format::eR8Uint &&
		        static_cast<bool>(textures.FindTexture(seed_id, seed)),
		        "could not seed a native R8 sampled image before the atomic bind");
		Dispatch(processor, code, image_b, output + 8);
		Complete(scheduler);
		CheckAtomicResult(graphics, renderer, image_b, output + 8, false);
		TextureCache::ImageDesc seed_c {
		    .info = DccImageDescription(image_c, vk::Format::eR8Uint, metadata_c)};
		seed_c.view_info.format = vk::Format::eR8Uint;
		const auto seed_c_id = textures.FindImage(seed_c, true);
		Require(static_cast<bool>(seed_c_id) &&
		        static_cast<bool>(textures.FindTexture(seed_c_id, seed_c)),
		        "could not seed a compressed native R8 sampled image");
		CheckMetadata(metadata_c, 0xff);
		auto sampled_pixels = ReadPixels<uint8_t>(graphics, scheduler, textures.GetImage(seed_c_id));
		Require(sampled_pixels == InitialPixels,
		        "the sampled R8 image did not hold its uncompressed guest texels");
		renderer.GetBufferCache().FillBuffer(metadata_c, DccBytes, 0, false);
		Complete(scheduler);
		Dispatch(processor, code, image_c, output + 16, metadata_c);
		Complete(scheduler);
		CheckCompressedAtomicResult(graphics, renderer, image_c, metadata_c,
		                            output + 16, {0, 0}, {0, 4, 8, 0});
		TextureCache::ImageDesc seed_d {
		    .info = DccImageDescription(image_d, vk::Format::eR8Uint, metadata_d)};
		seed_d.view_info.format = vk::Format::eR8Uint;
		const auto seed_d_id = textures.FindImage(seed_d, true);
		Require(static_cast<bool>(seed_d_id) &&
		        static_cast<bool>(textures.FindTexture(seed_d_id, seed_d)),
		        "could not seed a compressed native R8 sampled image");
		Dispatch(processor, code, image_d, output + 24, metadata_d);
		Complete(scheduler);
		CheckCompressedAtomicResult(graphics, renderer, image_d, metadata_d,
		                            output + 24, {InitialPixels[1], InitialPixels[2]},
		                            UpdatedPixels);
		TextureCache::ImageDesc candidate {
		    .info = DccImageDescription(image_e, vk::Format::eR32Uint, metadata_e)};
		candidate.view_info.format = vk::Format::eR32Uint;
		candidate.type = TextureCache::BindingType::Storage;
		candidate.candidate = true;
		Require(!textures.FindImageSpeculative(candidate, true),
		        "the compressed R8 candidate was speculatively materialized");
		CheckMetadata(metadata_e, 0x00);
		candidate.candidate = false;
		uint8_t mixed = 0x20;
		Require(Libs::LibKernel::Memory::TryWriteBacking(metadata_e + 1, &mixed, 1),
		        "could not write mixed R8 DCC metadata");
		ImageId mixed_id;
		{
			const Common::SoftExitScope soft;
			try {
				mixed_id = textures.FindImage(candidate, true);
			} catch (const Common::SoftExitError&) {
				Require(false, "mixed R8 DCC metadata exits");
			}
		}
		Require(static_cast<bool>(mixed_id) && IsPromotedR8(textures.GetImage(mixed_id).info),
		        "mixed R8 DCC metadata did not give a promoted image");
		Require(static_cast<bool>(textures.FindTexture(mixed_id, candidate)),
		        "could not bind the promoted image of mixed R8 DCC metadata");
		const auto mixed_pixels = ReadPixels<uint32_t>(graphics, scheduler, textures.GetImage(mixed_id));
		for (uint32_t x = 0; x < InitialPixels.size(); ++x) {
			if (mixed_pixels[x] != InitialPixels[x]) {
				std::fprintf(stderr, "texel %u is %u, expected %u\n", x, static_cast<uint32_t>(mixed_pixels[x]),
				             static_cast<uint32_t>(InitialPixels[x]));
			}
			Require(mixed_pixels[x] == InitialPixels[x],
			        "mixed R8 DCC metadata was not read as uncompressed texels, as for other formats");
		}
		CheckForeignViewRoundTrip(graphics, renderer, processor, code, image_b, output + 32);
		CheckOddByteConversion(graphics, renderer);
		CheckLinearExactEnd(graphics, renderer, output + Page / 2);
	}
	Require(sceKernelMunmap(code, GuestBytes) == 0, "could not unmap synthetic guest memory");
}

}

extern "C" int RunKytyR8ImageAtomicOrTest() {
	try {
		Common::InitializeThreads();
		Config::Initialize();
		Config::Load(Config::ConfigOptions {});
		KytyShimTests::TestVulkanDevice gpu;
		if (const auto* unavailable = gpu.Initialize(true, true)) {
			const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
			std::fprintf(stderr, "kyty_shim_r8_image_atomic_or: %s, no usable Vulkan device (%s)\n",
			             required ? "FAILED" : "skipped", unavailable);
			return required ? 1 : 77;
		}
		if (gpu.graphics.mirror_size == 0) {
			gpu.graphics.mirror_size = 32 * GuestMirror::WindowSize;
		}
		Require(gpu.graphics.CreateAllocator(), "could not create the Vulkan allocator");
		Probe(gpu.graphics);
		std::puts("kyty_shim_r8_image_atomic_or: ok");
		return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "kyty_shim_r8_image_atomic_or: FAILED: %s\n", error.what());
		return 1;
	}
}
