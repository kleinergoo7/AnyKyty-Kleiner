// Focused regression for the count-image source investigation: a storage
// producer and a sampled consumer must share one native image, the
// storage-write -> sampled-read transition must emit a barrier, a recycled
// native image must be re-initialized before it is trusted, and a re-upload
// from guest memory must leave the image in a consistent (not GPU-modified)
// state.
//
// This is synthetic: it does not need the title, a captured frame or the
// count image's 0xfbd7e10000 range.  It exercises the same image, view,
// barrier and lifetime code paths that the count image uses.

#include "TestVulkanDevice.h"

#include "common/alignment.h"
#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/image/imageTrace.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "prx/libkernel/include/Api.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace Libs::Graphics {

struct TextureCacheTestAccess {
	static ImageId Create(TextureCache& cache, const ImageInfo& info) {
		Common::ScopedLock lock {cache.m_lock};
		return cache.InsertImage(info);
	}

	static void CommitGpuWrite(TextureCache& cache, ImageId id) {
		Common::ScopedLock lock {cache.m_lock};
		cache.CommitGpuWrite(cache.m_slot_images[id]);
	}

	static void Free(TextureCache& cache, ImageId id) {
		Common::ScopedLock lock {cache.m_lock};
		cache.FreeImage(id);
	}
};

}

namespace {

using namespace Libs::Graphics;

constexpr const char*  Name       = "kyty_shim_count_image_source_tests";
constexpr Prospero::TileMode VolumeTile = Prospero::TileMode::kStandard4KB;

void Require(bool condition, const std::string& what) {
	if (condition) {
		return;
	}
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, what.c_str());
	std::exit(1);
}

ImageInfo MakeVolume(uint64_t base) {
	ImageInfo info {};
	info.guest_format    = Prospero::BufferFormat::k32UInt;
	info.pixel_format    = vk::Format::eR32Uint;
	info.type            = Prospero::ImageType::kColor3D;
	info.tile_mode       = VolumeTile;
	info.extent          = vk::Extent3D {1, 1, 1};
	info.resources       = {1, 1};
	info.bytes_per_block = 4;
	info.samples         = 1;
	info.pitch           = 0;

	TileTextureBlockLayout probe {};
	Require(TileGetTextureBlockLayout(info.guest_format, VolumeTile, true, probe),
	        "could not query the 4 KB 3-D tile layout");
	info.extent = vk::Extent3D {probe.block.block_width, probe.block.block_height,
	                            probe.block.block_depth};
	info.UpdateSize();
	info.data = {base, info.data.size};
	Require(info.data.size != 0, "synthetic 3-D image has no footprint");
	return info;
}

TextureCache::ImageDesc MakeDesc(const ImageInfo& info, bool storage) {
	TextureCache::ImageDesc desc {};
	desc.info                     = info;
	desc.type                     = storage ? TextureCache::BindingType::Storage
	                                        : TextureCache::BindingType::Texture;
	desc.view_info.format         = info.pixel_format;
	desc.view_info.type           = vk::ImageViewType::e3D;
	desc.view_info.aspect         = vk::ImageAspectFlagBits::eColor;
	desc.view_info.usage          = storage ? vk::ImageUsageFlagBits::eStorage
	                                        : vk::ImageUsageFlagBits::eSampled;
	desc.view_info.base_level     = 0;
	desc.view_info.level_count    = 1;
	desc.view_info.base_layer     = 0;
	desc.view_info.layer_count    = 1;
	return desc;
}

int Run(GraphicContext& graphics) {
	constexpr uint64_t GuestBytes = 0x40000;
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
	auto& textures  = renderer.GetTextureCache();
	scheduler.Begin(processor.GetCtx(), processor.GetUcfg(), processor.GetShCtx());

	const auto info = MakeVolume(base);
	auto       producer_desc = MakeDesc(info, true);
	auto       consumer_desc = MakeDesc(info, false);

	// 1. A storage producer and a sampled consumer of the same descriptor must
	//    resolve to one Image and one native image.  A split here would explain
	//    a stale sampled read while the producer's copy is current.
	const auto producer_id = textures.FindImage(producer_desc);
	Require(static_cast<bool>(producer_id), "storage producer image was not created");
	auto& producer = textures.GetImage(producer_id);
	const auto producer_serial = producer.serial;
	const auto producer_vk     = producer.backing.image;
	Require(producer_vk != nullptr, "producer image has no native backing");

	const auto consumer_id = textures.FindImage(consumer_desc);
	Require(static_cast<bool>(consumer_id), "sampled consumer image was not resolved");
	auto& consumer = textures.GetImage(consumer_id);
	Require(consumer_id == producer_id,
	        "storage and sampled descriptors resolved to different ImageIds");
	Require(consumer.serial == producer_serial,
	        "storage and sampled descriptors resolved to different allocation generations");
	Require(consumer.backing.image == producer_vk,
	        "storage and sampled descriptors resolved to different native images");

	const auto storage_view = textures.FindTexture(producer_id, producer_desc);
	const auto sampled_view = textures.FindTexture(consumer_id, consumer_desc);
	Require(storage_view != nullptr && sampled_view != nullptr,
	        "storage or sampled view creation failed");
	Require(storage_view != sampled_view, "storage and sampled requests reused one view");

	// 2. A storage write must be made visible to a sampled read by a barrier.
	//    The image is a volume, so the subresource range must cover layer 0/1.
	const ImageSubresourceRange range {0, 1, 0, 1};
	const auto write_barriers = consumer.GetBarriers(
	    vk::ImageLayout::eGeneral,
	    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
	    vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eComputeShader,
	    range);
	Require(!write_barriers.empty(), "storage write did not emit an initialization barrier");
	const auto read_barriers = consumer.GetBarriers(
	    vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderRead,
	    vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eAllGraphics, range);
	Require(!read_barriers.empty(), "storage-write -> sampled-read emitted no barrier");
	bool write_to_read = false;
	for (const auto& barrier: read_barriers) {
		constexpr auto writes = vk::AccessFlagBits2::eShaderWrite |
		                        vk::AccessFlagBits2::eShaderStorageWrite |
		                        vk::AccessFlagBits2::eMemoryWrite;
		constexpr auto reads = vk::AccessFlagBits2::eShaderRead |
		                       vk::AccessFlagBits2::eShaderSampledRead |
		                       vk::AccessFlagBits2::eShaderStorageRead |
		                       vk::AccessFlagBits2::eMemoryRead;
		if ((barrier.srcAccessMask & writes) != vk::AccessFlags2 {} &&
		    (barrier.dstAccessMask & reads) != vk::AccessFlags2 {}) {
			write_to_read = true;
		}
		Require(barrier.oldLayout == vk::ImageLayout::eGeneral &&
		            barrier.newLayout == vk::ImageLayout::eGeneral,
		        "the storage/sampled barrier changed an already-general layout");
	}
	Require(write_to_read, "the emitted barrier does not carry a write -> read dependency");

	// 3. A native image served from the recycler must not be trusted before it
	//    is initialized.  A fresh guest-backed image is CPU dirty, so the first
	//    FindTexture uploads it; this test records both halves of that contract.
	TextureCacheTestAccess::CommitGpuWrite(textures, producer_id);
	Require(consumer.SafeToDownload(), "a GPU-written image is not safe to download");
	const auto uploads_before = consumer.uploads;

	// 4. A CPU write into a small part of a GPU-written image retires the whole
	//    native image in the current cache.  The re-upload must at least leave
	//    the image consistent: the native image now mirrors guest memory and is
	//    therefore no longer GPU-modified.  The hazard itself (the untouched
	//    GPU bytes are replaced by guest memory) is recorded, not hidden.
	const auto invalidated = textures.InvalidateMemory(base + 0x40, sizeof(uint32_t));
	Require(invalidated, "a CPU invalidation inside a registered image was ignored");
	Require(consumer.IsCpuDirty(), "a CPU invalidation did not mark the image CPU dirty");
	if (consumer.IsGpuModified()) {
		std::fprintf(stderr,
		             "%s: LIFETIME-HAZARD: a %u-byte CPU write retired the whole GPU-written "
		             "image; the next upload replaces untouched GPU bytes with guest memory\n",
		             Name, static_cast<unsigned>(sizeof(uint32_t)));
	}
	(void)textures.FindTexture(consumer_id, consumer_desc);
	scheduler.Flush();
	scheduler.Finish();
	Require(consumer.uploads == uploads_before + 1,
	        "the CPU-dirty image was not re-uploaded from guest memory");
	Require(!consumer.IsGpuModified(),
	        "a re-uploaded image is still reported as GPU-modified (stale ownership state)");

	// 5. Recycling: destroying a native image and creating another with the same
	//    create info reuses the native image.  The new owner must see it as a
	//    fresh, CPU-dirty allocation so the upload path initializes it.
	const auto second_base = Common::AlignUp(base + info.data.size + 0x1000, uint64_t {0x10000});
	Require(second_base + info.data.size <= base + GuestBytes,
	        "synthetic second image does not fit the guest mapping");
	TextureCacheTestAccess::Free(textures, producer_id);
	scheduler.Flush();
	scheduler.Finish();
	const auto second_info = MakeVolume(second_base);
	const auto second_id   = TextureCacheTestAccess::Create(textures, second_info);
	Require(static_cast<bool>(second_id), "could not create the recycled synthetic image");
	auto& second = textures.GetImage(second_id);
	if (second.backing.image == producer_vk) {
		Require(second.backing.recycled,
		        "the cache reused a native image but did not mark it recycled");
	}
	Require(second.IsCpuDirty(), "a freshly created guest image is not CPU dirty");

	// 6. The trace parser must not match anything while the trace is disabled.
	if (!ImageTrace::Enabled()) {
		Require(!ImageTrace::EnabledFor(base, info.data.size),
		        "the disabled trace matched an image footprint");
	}

	std::printf("%s: ok\n", Name);
	return 0;
}

} // namespace

extern "C" int RunKytyCountImageSourceTest() {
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
