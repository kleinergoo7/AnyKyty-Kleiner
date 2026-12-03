#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/image/imageView.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

using namespace Libs::Graphics;

void Require(bool condition, const char* what) {
	if (condition) return;
	std::fprintf(stderr, "kyty_shim_r8_promoted_dcc: FAILED %s\n", what);
	std::exit(1);
}

ImageInfo MakeR8Info(vk::Format pixel_format, Prospero::BufferFormat guest_format, bool with_dcc,
                     uint64_t meta_addr = 0x200060000ull, bool alpha_msb = false, uint32_t clear_word = 0u) {
	ImageInfo info {};
	info.data            = {0x200000000ull, 0x60000ull};
	info.pixel_format    = pixel_format;
	info.guest_format    = guest_format;
	info.type            = Prospero::ImageType::kColor2D;
	info.extent          = vk::Extent3D {640u, 360u, 1u};
	info.resources       = {1u, 1u};
	info.bytes_per_block = 1u;
	info.samples         = 1u;
	info.tile_mode       = Prospero::TileMode::kRenderTarget;
	if (with_dcc) {
		info.metadata.kind          = ImageMetadataKind::Dcc;
		info.metadata.range         = {meta_addr, 0x1000ull};
		info.metadata.dcc_alpha_msb = alpha_msb;
		info.metadata.clear_word    = clear_word;
	}
	return info;
}

TextureCache::ImageDesc MakeR8Desc(vk::Format pixel_format, vk::Format view_format, Prospero::BufferFormat guest_format,
                                   bool alpha_msb) {
	TextureCache::ImageDesc desc {};
	desc.info             = MakeR8Info(pixel_format, guest_format, true, 0x200060000ull, alpha_msb);
	desc.view_info.format = view_format;
	desc.type             = TextureCache::BindingType::Texture;
	return desc;
}

void CheckPromotedR8Serves() {
	const auto promoted_plain = MakeR8Info(vk::Format::eR32Uint, Prospero::BufferFormat::k8UInt, false);
	const auto promoted_dcc   = MakeR8Info(vk::Format::eR32Uint, Prospero::BufferFormat::k8UInt, true);

	const std::array<std::pair<vk::Format, Prospero::BufferFormat>, 5> formats {{
	    {vk::Format::eR8Uint, Prospero::BufferFormat::k8UInt},
	    {vk::Format::eR8Sint, Prospero::BufferFormat::k8SInt},
	    {vk::Format::eR8Unorm, Prospero::BufferFormat::k8UNorm},
	    {vk::Format::eR8Snorm, Prospero::BufferFormat::k8SNorm},
	    {vk::Format::eR8Srgb, Prospero::BufferFormat::k8UNorm},
	}};
	for (const auto& [vk_fmt, guest_fmt]: formats) {
		const auto req_plain = MakeR8Info(vk_fmt, guest_fmt, false);
		const auto req_dcc   = MakeR8Info(vk_fmt, guest_fmt, true);
		Require(TextureCache::PromotedR8Serves(promoted_plain, req_plain), "plain promoted serves plain R8 view");
		Require(TextureCache::PromotedR8Serves(promoted_dcc, req_dcc), "DCC promoted serves matching DCC R8 view");
		Require(TextureCache::PromotedR8Serves(promoted_dcc, req_plain), "DCC promoted serves metadata-free R8 view");
		Require(TextureCache::PromotedR8Serves(promoted_plain, req_dcc), "plain promoted serves DCC R8 view");
	}

	const auto req_other_range = MakeR8Info(vk::Format::eR8Uint, Prospero::BufferFormat::k8UInt, true, 0x200070000ull);
	Require(!TextureCache::PromotedR8Serves(promoted_dcc, req_other_range),
	        "mismatched DCC metadata range is refused");

	const auto req_other_alpha = MakeR8Info(vk::Format::eR8Uint, Prospero::BufferFormat::k8UInt, true, 0x200060000ull, true);
	Require(!TextureCache::PromotedR8Serves(promoted_dcc, req_other_alpha),
	        "mismatched DCC alpha MSB is refused");

	auto req_cmask            = MakeR8Info(vk::Format::eR8Uint, Prospero::BufferFormat::k8UInt, true);
	req_cmask.metadata.kind   = ImageMetadataKind::Cmask;
	Require(!TextureCache::PromotedR8Serves(promoted_dcc, req_cmask), "non-DCC Cmask metadata is refused");

	auto req_htile          = MakeR8Info(vk::Format::eR8Uint, Prospero::BufferFormat::k8UInt, true);
	req_htile.metadata.kind = ImageMetadataKind::Htile;
	Require(!TextureCache::PromotedR8Serves(promoted_dcc, req_htile), "non-DCC Htile metadata is refused");

	auto req_stencil_comp                        = MakeR8Info(vk::Format::eR8Uint, Prospero::BufferFormat::k8UInt, true);
	req_stencil_comp.metadata.stencil_compressed = true;
	Require(!TextureCache::PromotedR8Serves(promoted_dcc, req_stencil_comp),
	        "stencil-compressed metadata is refused");

	auto promoted_stencil_comp                        = promoted_dcc;
	promoted_stencil_comp.metadata.stencil_compressed = true;
	Require(!TextureCache::PromotedR8Serves(promoted_stencil_comp,
	                                        MakeR8Info(vk::Format::eR8Uint, Prospero::BufferFormat::k8UInt, true)),
	        "promoted image with stencil_compressed is refused");

	auto req_bad_extent         = MakeR8Info(vk::Format::eR8Uint, Prospero::BufferFormat::k8UInt, true);
	req_bad_extent.extent.width = 320u;
	Require(!TextureCache::PromotedR8Serves(promoted_dcc, req_bad_extent), "mismatched extent is refused");
}

void CheckPromotedR8ColorClears() {
	vk::ClearColorValue clear {};
	const auto uint_raw = MakeR8Desc(vk::Format::eR8Uint, vk::Format::eR8Uint, Prospero::BufferFormat::k8UInt, false);
	const auto uint_rewritten =
	    MakeR8Desc(vk::Format::eR8Uint, vk::Format::eR8G8B8A8Uint, Prospero::BufferFormat::k8UInt, false);
	Require(TextureCache::DecodePromotedR8ColorClear(uint_raw, 0x00u, clear) && clear.uint32[0] == 0u &&
	            clear.uint32[1] == 0u && clear.uint32[2] == 0u && clear.uint32[3] == 0u,
	        "R8Uint 0x00 clears promoted R32Uint to zero");
	Require(TextureCache::DecodePromotedR8ColorClear(uint_rewritten, 0x00u, clear) && clear.uint32[0] == 0u,
	        "rewritten R8G8B8A8Uint 0x00 clears promoted R32Uint to zero");
	for (const uint8_t code: {uint8_t {0x40u}, uint8_t {0x80u}, uint8_t {0xc0u}, uint8_t {0xffu}}) {
		Require(!TextureCache::DecodePromotedR8ColorClear(uint_raw, code, clear),
		        "R8Uint rejects non-zero DCC clear codes");
		Require(!TextureCache::DecodePromotedR8ColorClear(uint_rewritten, code, clear),
		        "rewritten R8G8B8A8Uint rejects non-zero DCC clear codes");
	}

	const auto unorm_msb1 = MakeR8Desc(vk::Format::eR8Unorm, vk::Format::eR8Unorm, Prospero::BufferFormat::k8UNorm, true);
	const auto unorm_rewritten_msb1 =
	    MakeR8Desc(vk::Format::eR8Unorm, vk::Format::eR8G8B8A8Unorm, Prospero::BufferFormat::k8UNorm, true);
	const auto unorm_msb0 = MakeR8Desc(vk::Format::eR8Unorm, vk::Format::eR8Unorm, Prospero::BufferFormat::k8UNorm, false);

	Require(TextureCache::DecodePromotedR8ColorClear(unorm_msb1, 0x40u, clear) && clear.uint32[0] == 0xffu &&
	            clear.uint32[1] == 0u && clear.uint32[2] == 0u && clear.uint32[3] == 0u,
	        "R8Unorm alpha-MSB 0x40 encodes low byte 0xff with zero upper bits");
	Require(TextureCache::DecodePromotedR8ColorClear(unorm_rewritten_msb1, 0x40u, clear) && clear.uint32[0] == 0xffu,
	        "rewritten R8G8B8A8Unorm alpha-MSB 0x40 matches 1-channel R8Unorm");
	Require(TextureCache::DecodePromotedR8ColorClear(unorm_msb1, 0x80u, clear) && clear.uint32[0] == 0u,
	        "R8Unorm alpha-MSB 0x80 encodes low byte 0x00");
	Require(TextureCache::DecodePromotedR8ColorClear(unorm_rewritten_msb1, 0x80u, clear) && clear.uint32[0] == 0u,
	        "rewritten R8G8B8A8Unorm alpha-MSB 0x80 matches 1-channel R8Unorm");
	Require(TextureCache::DecodePromotedR8ColorClear(unorm_msb0, 0x80u, clear) && clear.uint32[0] == 0xffu,
	        "R8Unorm alpha-LSB 0x80 encodes low byte 0xff");
	Require(TextureCache::DecodePromotedR8ColorClear(unorm_msb1, 0xc0u, clear) && clear.uint32[0] == 0xffu,
	        "R8Unorm 0xc0 encodes low byte 0xff");

	const auto srgb_raw = MakeR8Desc(vk::Format::eR8Srgb, vk::Format::eR8Srgb, Prospero::BufferFormat::k8UNorm, true);
	const auto srgb_rewritten =
	    MakeR8Desc(vk::Format::eR8Srgb, vk::Format::eR8G8B8A8Srgb, Prospero::BufferFormat::k8UNorm, true);
	Require(!TextureCache::DecodePromotedR8ColorClear(srgb_raw, 0xc0u, clear) &&
	            !TextureCache::DecodePromotedR8ColorClear(srgb_rewritten, 0xc0u, clear),
	        "rewritten R8G8B8A8Srgb matches R8Srgb clear decode");

	const auto promoted = MakeR8Info(vk::Format::eR32Uint, Prospero::BufferFormat::k8UInt, true);
	Require(TextureCache::PromotedR8ColorClearFormatCompatible(promoted, uint_rewritten, vk::Format::eR8Uint),
	        "promoted R8G8B8A8Uint view is clear-compatible with R8Uint memo");
	Require(TextureCache::PromotedR8ColorClearFormatCompatible(promoted, unorm_rewritten_msb1, vk::Format::eR8Unorm),
	        "promoted R8G8B8A8Unorm view is clear-compatible with R8Unorm memo");
	const auto srgb_skip_degamma =
	    MakeR8Desc(vk::Format::eR8Srgb, vk::Format::eR8G8B8A8Unorm, Prospero::BufferFormat::k8UNorm, true);
	Require(TextureCache::PromotedR8ColorClearFormatCompatible(promoted, srgb_skip_degamma, vk::Format::eR8Srgb),
	        "promoted skip-degamma R8G8B8A8Unorm view is clear-compatible with R8Srgb memo");
	Require(!TextureCache::PromotedR8ColorClearFormatCompatible(promoted, uint_rewritten, vk::Format::eR8Unorm),
	        "mismatched R8Uint vs R8Unorm clear formats are rejected");
	Require(UnpromotedR8ViewFormat(PromotedR8ViewFormat(vk::Format::eR8Uint)) == vk::Format::eR8Uint,
	        "UnpromotedR8ViewFormat inverts PromotedR8ViewFormat");
}

}

int main() {
	CheckPromotedR8Serves();
	CheckPromotedR8ColorClears();
	std::printf("kyty_shim_r8_promoted_dcc: ok\n");
	return 0;
}
